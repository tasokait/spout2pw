#include <stdint.h>
#include <assert.h>
#define __WINESRC__

#include <ntstatus.h>

#define WIN32_NO_STATUS
#include <stdarg.h>
#include <windef.h>

#include <winbase.h>
#include <winuser.h>

#include <ntuser.h>

#include "wine/unixlib.h"
#include "wine/debug.h"
#include <vulkan/vulkan.h>

#ifndef ALL_USER32_CALLBACKS
#define NtUserCallDispatchCallback 0

/* NtUserCallDispatchCallback params */
struct dispatch_callback_params {
    UINT64 callback;
};

NTSYSAPI NTSTATUS KeUserModeCallback(ULONG id, const void *args, ULONG len,
                                     void **ret_ptr, ULONG *ret_len);

static inline NTSTATUS
KeUserDispatchCallback(const struct dispatch_callback_params *params, ULONG len,
                       void **ret_ptr, ULONG *ret_len) {
    if (!params->callback)
        return STATUS_ENTRYPOINT_NOT_FOUND;
    return KeUserModeCallback(NtUserCallDispatchCallback, params, len, ret_ptr,
                              ret_len);
}

#endif

extern int spout2pw_unixlib_ready;
struct receiver_params {
    struct dispatch_callback_params dispatch;
    void *receiver;
};

#define RECEIVER_DISCONNECTED (1 << 0)
#define RECEIVER_TEXTURE_UPDATED (1 << 1)
#define RECEIVER_TEXTURE_INVALID (1 << 2)

WINE_DEFAULT_DEBUG_CHANNEL(spout2pw);

typedef enum {WINE_VER_CHECK, DRIVER_LEGACY_CHECK} env_check;

struct source_info {
    uint64_t resource_size;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t format;
    uint32_t usage;
    uint32_t bind_flags;
    int32_t opaque_fd;
    int32_t dma_buf_fd;
    int offset;
    uint64_t modifier;
    int stride;
    uintptr_t kmt_handle;
    volatile uint32_t *changed; //for signaling to unix side if the texture is changed
    volatile uint32_t *ready; //flag for loop is started and also errors
    uint64_t vk_image;
    UINT type; //1 means using fd import and 0 means dxvk interop, I rather keep it unsigned int, so if any other type needed to be added, we can just add a typedef enum for it.
    void *ret_source;
};

struct receiver_check_ret {
    int changed;
    struct source_info newinfo;
};

#define FRAME_IS_NEW (1 << 0)

struct lock_texture_return {
    struct dispatch_callback_params dispatch;
    int32_t retval;
    uint32_t flags;
    uint64_t frame_count;
};

struct pw_consumer_shared{
    void *spout_sender;
    char* name;
    uint64_t modifier;
    uint32_t width;
    uint32_t height;
    int32_t stride;
    uint32_t offset;
    int pwfd; //owned by pipewire
    int vkfd; //owned by vulkan
    int ownfd; //owned by us for doing whatever we want with the fd, if needed.
    int dxfd; //owned by directx first, but it gonna disolve into vulkan after the function that set it returns
    UINT type; //1 means using fd import and 0 means dxvk interop, I rather keep it unsigned int, so if any other type needed to be added, we can just add a typedef enum for it.
    uint64_t vk_image;
    uintptr_t handle;
};

struct startup_params {
    UINT64 create_spout_sender;
    UINT64 destroy_spout_sender;
    char *error_msg;
};

struct create_source_params {
    const char *sender_name;
    void *receiver;
    struct source_info *info;
};

struct update_source_params {
    void *source;
    struct source_info info;
};

struct getenv_params {
    int var;
    const char *val;
};

/* 0 when detection failed; the caller then keeps its compiled-in value. */
struct reqid_params {
    unsigned int req;
};

enum spout2pw_funcs {
    unix_getenv,
    unix_startup,
    unix_create_source,
    unix_destroy_source,
    unix_initpw,
    unix_get_d3dkmt_reqid,
    unix_funcs_count
};

#define UNIX_CALL(func, params) WINE_UNIX_CALL(unix_##func, params)
