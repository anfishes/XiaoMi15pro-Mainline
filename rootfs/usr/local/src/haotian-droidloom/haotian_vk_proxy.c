/*
 * libhaotian_vk_proxy.so — Android Vulkan ICD proxy for Mesa Turnip (a8xx) on Haotian
 *
 * Root cause fixed:
 *   Tencent WeChat (com.tencent.mm) bundles a custom Flutter Impeller engine
 *   (libflutter.so, KHRSwapchainImplVK on FlutterTextureView / SurfaceTexture)
 *   that violates Vulkan VUID-vkQueueSubmit-pWaitSemaphores-03238 on frame 0+:
 *     1. AcquireNextDrawable calls vkAcquireNextImageKHR -> vkAcquireImageANDROID,
 *        signaling binary semaphore S.
 *     2. AcquireNextDrawable submits a write-barrier vkQueueSubmit waiting on S
 *        (consuming & resetting binary semaphore S per Vulkan spec).
 *     3. Present submits the render vkQueueSubmit waiting on the SAME already-
 *        consumed binary semaphore S a second time.
 *   On Mesa 26.3.0 Turnip (VK_QUEUE_SUBMIT_MODE_THREADED_ON_DEMAND), waiting on
 *   an already-consumed binary syncobj spawns the queue submit thread and blocks
 *   1.raster forever inside drmSyncobjTimelineWait(..., INT64_MAX), freezing the
 *   UI thread on the next FlutterTextureView.changeSurfaceSize().
 *
 * Solution:
 *   Bind-mounted at /vendor/lib64/hw/vulkan.freedreno.so while the real Turnip
 *   ICD is bind-mounted at /vendor/lib64/hw/vulkan.freedreno.real.so (inside
 *   Android's sphal linker namespace permitted paths). Tracks per-VkDevice binary
 *   (non-timeline, non-opaque-external) VkSemaphore state and strips illegal
 *   double-waits on already-consumed binary semaphores before forwarding to Turnip.
 *   Spec-compliant Vulkan applications incur zero allocations on the fast path.
 *
 * Build (Android Bionic aarch64, freestanding against Android libc.so + libdl.so):
 *   clang --target=aarch64-linux-android35 -fPIC -O2 -Wall -Wextra \
 *     -ffreestanding -fno-stack-protector -shared -nostdlib \
 *     -Wl,-soname,libhaotian_vk_proxy.so -fuse-ld=lld \
 *     -o libhaotian_vk_proxy.so haotian_vk_proxy.c libc.so libdl.so
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -------------------------------------------------------------------------- */
/* Minimal Bionic LP64 external declarations (zero glibc header ABI mixing)   */
/* -------------------------------------------------------------------------- */

extern void *malloc(size_t size);
extern void *calloc(size_t nmemb, size_t size);
extern void free(void *ptr);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int strcmp(const char *a, const char *b);
extern int sched_yield(void);

extern void *dlopen(const char *filename, int flags);
extern void *dlsym(void *handle, const char *symbol);

/* Android Bionic LP64 dlfcn.h constants */
#define BIONIC_RTLD_LOCAL 0x00000
#define BIONIC_RTLD_LAZY  0x00001
#define BIONIC_RTLD_NOW   0x00002

#define ANDROID_LOG_WARN  5
#define ANDROID_LOG_ERROR 6

typedef int (*pfn_android_log_print)(int prio, const char *tag, const char *fmt, ...);

static pfn_android_log_print g_log_print = NULL;
static uint32_t g_log_init_state = 0; /* 0=uninit, 1=initing, 2=done */

static void vk_log(int prio, const char *fmt, uint64_t a, uint64_t b) {
    uint32_t st = __atomic_load_n(&g_log_init_state, __ATOMIC_ACQUIRE);
    if (st == 0) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_log_init_state, &expected, 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            void *h = dlopen("liblog.so", BIONIC_RTLD_LAZY | BIONIC_RTLD_LOCAL);
            if (h) {
                g_log_print = (pfn_android_log_print)dlsym(h, "__android_log_print");
            }
            __atomic_store_n(&g_log_init_state, 2, __ATOMIC_RELEASE);
        }
    }
    if (__atomic_load_n(&g_log_init_state, __ATOMIC_ACQUIRE) == 2 && g_log_print) {
        g_log_print(prio, "HaotianVkProxy", fmt, (unsigned long long)a, (unsigned long long)b);
    }
}

/* -------------------------------------------------------------------------- */
/* Tiny freestanding spinlock (zero pthread_mutex_t ABI mismatch risk)        */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint32_t v;
} spinlock_t;

static inline void spin_lock(spinlock_t *l) {
    uint32_t spins = 0;
    while (__atomic_exchange_n(&l->v, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(&l->v, __ATOMIC_RELAXED) != 0) {
            if (++spins > 64) {
                sched_yield();
                spins = 0;
            }
        }
    }
}

static inline void spin_unlock(spinlock_t *l) {
    __atomic_store_n(&l->v, 0, __ATOMIC_RELEASE);
}

/* -------------------------------------------------------------------------- */
/* Android hwvulkan HAL ABI (verified byte-for-byte against Turnip 26.3.0)    */
/* -------------------------------------------------------------------------- */

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint64_t VkFlags64;
typedef uint32_t VkStructureType;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void *VkQueue;
typedef uint64_t VkSemaphore;
typedef uint64_t VkFence;
typedef uint64_t VkImage;
typedef uint64_t VkSwapchainKHR;
typedef void (*PFN_vkVoidFunction)(void);

#define VK_SUCCESS 0
#define VK_SUBOPTIMAL_KHR 1000001003
#define VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO 1000077000u
#define VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO   1000207002u
#define VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO 1000207003u
#define VK_SEMAPHORE_TYPE_TIMELINE 1u
#define VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT 0x00000001u
#define VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT   0x00000010u

typedef struct VkBaseInStructure {
    VkStructureType sType;
    const struct VkBaseInStructure *pNext;
} VkBaseInStructure;

typedef struct VkSemaphoreCreateInfo {
    VkStructureType sType;
    const void *pNext;
    VkFlags flags;
} VkSemaphoreCreateInfo;

typedef struct VkSemaphoreTypeCreateInfo {
    VkStructureType sType;
    const void *pNext;
    uint32_t semaphoreType;
    uint64_t initialValue;
} VkSemaphoreTypeCreateInfo;

typedef struct VkExportSemaphoreCreateInfo {
    VkStructureType sType;
    const void *pNext;
    VkFlags handleTypes;
} VkExportSemaphoreCreateInfo;

typedef struct VkImportSemaphoreFdInfoKHR {
    VkStructureType sType;
    const void *pNext;
    VkSemaphore semaphore;
    VkFlags flags;
    VkFlags handleType;
    int fd;
} VkImportSemaphoreFdInfoKHR;

typedef struct VkSemaphoreGetFdInfoKHR {
    VkStructureType sType;
    const void *pNext;
    VkSemaphore semaphore;
    VkFlags handleType;
} VkSemaphoreGetFdInfoKHR;

typedef struct VkSubmitInfo {
    VkStructureType sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore *pWaitSemaphores;
    const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount;
    const void *const *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;

typedef struct VkTimelineSemaphoreSubmitInfo {
    VkStructureType sType;
    const void *pNext;
    uint32_t waitSemaphoreValueCount;
    const uint64_t *pWaitSemaphoreValues;
    uint32_t signalSemaphoreValueCount;
    const uint64_t *pSignalSemaphoreValues;
} VkTimelineSemaphoreSubmitInfo;

typedef struct VkSemaphoreSubmitInfo {
    VkStructureType sType;
    const void *pNext;
    VkSemaphore semaphore;
    uint64_t value;
    VkFlags64 stageMask;
    uint32_t deviceIndex;
} VkSemaphoreSubmitInfo;

typedef struct VkSubmitInfo2 {
    VkStructureType sType;
    const void *pNext;
    VkFlags flags;
    uint32_t waitSemaphoreInfoCount;
    const VkSemaphoreSubmitInfo *pWaitSemaphoreInfos;
    uint32_t commandBufferInfoCount;
    const void *pCommandBufferInfos;
    uint32_t signalSemaphoreInfoCount;
    const VkSemaphoreSubmitInfo *pSignalSemaphoreInfos;
} VkSubmitInfo2;

typedef struct VkBindSparseInfo {
    VkStructureType sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore *pWaitSemaphores;
    uint32_t bufferBindCount;
    const void *pBufferBinds;
    uint32_t imageOpaqueBindCount;
    const void *pImageOpaqueBinds;
    uint32_t imageBindCount;
    const void *pImageBinds;
    uint32_t signalSemaphoreCount;
    const VkSemaphore *pSignalSemaphores;
} VkBindSparseInfo;

typedef struct VkAcquireNextImageInfoKHR {
    VkStructureType sType;
    const void *pNext;
    VkSwapchainKHR swapchain;
    uint64_t timeout;
    VkSemaphore semaphore;
    VkFence fence;
    uint32_t deviceMask;
} VkAcquireNextImageInfoKHR;

typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);
typedef VkResult (*PFN_vkEnumerateInstanceExtensionProperties)(const char *, uint32_t *, void *);
typedef VkResult (*PFN_vkCreateInstance)(const void *, const void *, VkInstance *);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const void *, const void *, VkDevice *);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void *);
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef void (*PFN_vkGetDeviceQueue2)(VkDevice, const void *, VkQueue *);
typedef VkResult (*PFN_vkCreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo *, const void *, VkSemaphore *);
typedef void (*PFN_vkDestroySemaphore)(VkDevice, VkSemaphore, const void *);
typedef VkResult (*PFN_vkAcquireImageANDROID)(VkDevice, VkImage, int, VkSemaphore, VkFence);
typedef VkResult (*PFN_vkAcquireNextImageKHR)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *);
typedef VkResult (*PFN_vkAcquireNextImage2KHR)(VkDevice, const VkAcquireNextImageInfoKHR *, uint32_t *);
typedef VkResult (*PFN_vkImportSemaphoreFdKHR)(VkDevice, const VkImportSemaphoreFdInfoKHR *);
typedef VkResult (*PFN_vkGetSemaphoreFdKHR)(VkDevice, const VkSemaphoreGetFdInfoKHR *, int *);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkQueueSubmit2)(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence);
typedef VkResult (*PFN_vkQueueBindSparse)(VkQueue, uint32_t, const VkBindSparseInfo *, VkFence);
typedef VkResult (*PFN_vkQueueSignalReleaseImageANDROID)(VkQueue, uint32_t, const VkSemaphore *, VkImage, int *);

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id, struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
} hw_module_t;

typedef struct hwvulkan_module_t {
    hw_module_t common;
} hwvulkan_module_t;

typedef struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
} hw_device_t;

typedef struct hwvulkan_device_t {
    hw_device_t common;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
} hwvulkan_device_t;

_Static_assert(sizeof(hwvulkan_module_t) == 248, "hwvulkan_module_t must be 248 bytes");
_Static_assert(sizeof(hwvulkan_device_t) == 144, "hwvulkan_device_t must be 144 bytes");

/* -------------------------------------------------------------------------- */
/* Per-VkDevice Binary Semaphore State Hash Table                             */
/* -------------------------------------------------------------------------- */

enum {
    SEM_SLOT_EMPTY = 0,
    SEM_UNSIGNALED = 1,
    SEM_SIGNALED   = 2,
    SEM_CONSUMED   = 3,
    SEM_SLOT_TOMB  = 4,
};

typedef struct {
    VkSemaphore key;
    uint8_t state;
} sem_entry_t;

typedef struct {
    VkDevice device;
    spinlock_t lock;
    sem_entry_t *entries;
    size_t cap;   /* power of 2 */
    size_t used;  /* live + tombstones */
    size_t live;

    /* Real driver dispatch pointers for this VkDevice */
    PFN_vkGetDeviceProcAddr            gdpa;
    PFN_vkDestroyDevice                DestroyDevice;
    PFN_vkGetDeviceQueue               GetDeviceQueue;
    PFN_vkGetDeviceQueue2              GetDeviceQueue2;
    PFN_vkCreateSemaphore              CreateSemaphore;
    PFN_vkDestroySemaphore             DestroySemaphore;
    PFN_vkAcquireImageANDROID          AcquireImageANDROID;
    PFN_vkAcquireNextImageKHR          AcquireNextImageKHR;
    PFN_vkAcquireNextImage2KHR         AcquireNextImage2KHR;
    PFN_vkImportSemaphoreFdKHR         ImportSemaphoreFdKHR;
    PFN_vkGetSemaphoreFdKHR            GetSemaphoreFdKHR;
    PFN_vkQueueSubmit                  QueueSubmit;
    PFN_vkQueueSubmit2                 QueueSubmit2;
    PFN_vkQueueSubmit2                 QueueSubmit2KHR;
    PFN_vkQueueBindSparse              QueueBindSparse;
    PFN_vkQueueSignalReleaseImageANDROID QueueSignalReleaseImageANDROID;
} device_state_t;

typedef struct {
    VkQueue queue;
    device_state_t *dev;
} queue_map_entry_t;

#define MAX_DEVICES 64
#define MAX_QUEUES  256

static spinlock_t g_global_lock = {0};
static void *g_real_so = NULL;
static const hwvulkan_module_t *g_real_hmi = NULL;
static PFN_vkGetInstanceProcAddr g_real_gipa = NULL;
static PFN_vkCreateInstance g_real_create_instance = NULL;
static PFN_vkCreateDevice g_real_create_device = NULL;
static PFN_vkGetDeviceProcAddr g_real_gdpa = NULL;

static device_state_t *g_devices[MAX_DEVICES];
static queue_map_entry_t g_queues[MAX_QUEUES];
static uint64_t g_stripped_double_waits = 0;
static uint64_t g_unsignaled_wait_notes = 0;

static inline size_t sem_hash(VkSemaphore s) {
    uint64_t x = (uint64_t)s;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x;
}

static bool sem_table_grow(device_state_t *d, size_t new_cap) {
    sem_entry_t *ne = (sem_entry_t *)calloc(new_cap, sizeof(sem_entry_t));
    if (!ne) return false;
    size_t mask = new_cap - 1;
    size_t live = 0;
    if (d->entries) {
        for (size_t i = 0; i < d->cap; i++) {
            uint8_t st = d->entries[i].state;
            if (st == SEM_UNSIGNALED || st == SEM_SIGNALED || st == SEM_CONSUMED) {
                size_t idx = sem_hash(d->entries[i].key) & mask;
                while (ne[idx].state != SEM_SLOT_EMPTY) idx = (idx + 1) & mask;
                ne[idx] = d->entries[i];
                live++;
            }
        }
        free(d->entries);
    }
    d->entries = ne;
    d->cap = new_cap;
    d->used = live;
    d->live = live;
    return true;
}

static sem_entry_t *sem_find_locked(device_state_t *d, VkSemaphore s) {
    if (!s || !d->entries || d->cap == 0) return NULL;
    size_t mask = d->cap - 1;
    size_t idx = sem_hash(s) & mask;
    for (size_t step = 0; step < d->cap; step++) {
        uint8_t st = d->entries[idx].state;
        if (st == SEM_SLOT_EMPTY) return NULL;
        if (st != SEM_SLOT_TOMB && d->entries[idx].key == s) {
            return &d->entries[idx];
        }
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static void sem_insert_locked(device_state_t *d, VkSemaphore s, uint8_t state) {
    if (!s) return;
    if (!d->entries || d->cap == 0) {
        if (!sem_table_grow(d, 256)) return;
    } else if ((d->used + 1) * 10 >= d->cap * 6) {
        size_t next_cap = (d->live * 4 >= d->cap) ? (d->cap * 2) : d->cap;
        if (!sem_table_grow(d, next_cap)) return;
    }
    size_t mask = d->cap - 1;
    size_t idx = sem_hash(s) & mask;
    size_t first_tomb = d->cap;
    for (size_t step = 0; step < d->cap; step++) {
        uint8_t st = d->entries[idx].state;
        if (st == SEM_SLOT_EMPTY) {
            size_t dst = (first_tomb < d->cap) ? first_tomb : idx;
            if (dst == idx) d->used++;
            d->live++;
            d->entries[dst].key = s;
            d->entries[dst].state = state;
            return;
        }
        if (st == SEM_SLOT_TOMB) {
            if (first_tomb == d->cap) first_tomb = idx;
        } else if (d->entries[idx].key == s) {
            d->entries[idx].state = state;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

static void sem_remove_locked(device_state_t *d, VkSemaphore s) {
    sem_entry_t *e = sem_find_locked(d, s);
    if (e) {
        e->key = 0;
        e->state = SEM_SLOT_TOMB;
        if (d->live > 0) d->live--;
    }
}

static void device_populate_funcs(device_state_t *d, PFN_vkGetDeviceProcAddr gdpa) {
    d->gdpa = gdpa;
    if (!gdpa) return;
    d->DestroyDevice          = (PFN_vkDestroyDevice)gdpa(d->device, "vkDestroyDevice");
    d->GetDeviceQueue         = (PFN_vkGetDeviceQueue)gdpa(d->device, "vkGetDeviceQueue");
    d->GetDeviceQueue2        = (PFN_vkGetDeviceQueue2)gdpa(d->device, "vkGetDeviceQueue2");
    d->CreateSemaphore        = (PFN_vkCreateSemaphore)gdpa(d->device, "vkCreateSemaphore");
    d->DestroySemaphore       = (PFN_vkDestroySemaphore)gdpa(d->device, "vkDestroySemaphore");
    d->AcquireImageANDROID    = (PFN_vkAcquireImageANDROID)gdpa(d->device, "vkAcquireImageANDROID");
    d->AcquireNextImageKHR    = (PFN_vkAcquireNextImageKHR)gdpa(d->device, "vkAcquireNextImageKHR");
    d->AcquireNextImage2KHR   = (PFN_vkAcquireNextImage2KHR)gdpa(d->device, "vkAcquireNextImage2KHR");
    d->ImportSemaphoreFdKHR   = (PFN_vkImportSemaphoreFdKHR)gdpa(d->device, "vkImportSemaphoreFdKHR");
    d->GetSemaphoreFdKHR      = (PFN_vkGetSemaphoreFdKHR)gdpa(d->device, "vkGetSemaphoreFdKHR");
    d->QueueSubmit            = (PFN_vkQueueSubmit)gdpa(d->device, "vkQueueSubmit");
    d->QueueSubmit2           = (PFN_vkQueueSubmit2)gdpa(d->device, "vkQueueSubmit2");
    d->QueueSubmit2KHR        = (PFN_vkQueueSubmit2)gdpa(d->device, "vkQueueSubmit2KHR");
    d->QueueBindSparse        = (PFN_vkQueueBindSparse)gdpa(d->device, "vkQueueBindSparse");
    d->QueueSignalReleaseImageANDROID =
        (PFN_vkQueueSignalReleaseImageANDROID)gdpa(d->device, "vkQueueSignalReleaseImageANDROID");
}

static device_state_t *get_or_create_device(VkDevice device, bool create) {
    if (!device) return NULL;
    spin_lock(&g_global_lock);
    for (size_t i = 0; i < MAX_DEVICES; i++) {
        if (g_devices[i] && g_devices[i]->device == device) {
            device_state_t *d = g_devices[i];
            spin_unlock(&g_global_lock);
            return d;
        }
    }
    if (!create) {
        spin_unlock(&g_global_lock);
        return NULL;
    }
    device_state_t *d = (device_state_t *)calloc(1, sizeof(device_state_t));
    if (d) {
        d->device = device;
        PFN_vkGetDeviceProcAddr gdpa = g_real_gdpa;
        device_populate_funcs(d, gdpa);
        bool stored = false;
        for (size_t i = 0; i < MAX_DEVICES; i++) {
            if (!g_devices[i]) {
                g_devices[i] = d;
                stored = true;
                break;
            }
        }
        if (!stored) {
            free(d);
            d = NULL;
        }
    }
    spin_unlock(&g_global_lock);
    return d;
}

static void register_queue(VkQueue queue, device_state_t *dev) {
    if (!queue || !dev) return;
    spin_lock(&g_global_lock);
    for (size_t i = 0; i < MAX_QUEUES; i++) {
        if (g_queues[i].queue == queue) {
            g_queues[i].dev = dev;
            spin_unlock(&g_global_lock);
            return;
        }
    }
    for (size_t i = 0; i < MAX_QUEUES; i++) {
        if (g_queues[i].queue == NULL) {
            g_queues[i].queue = queue;
            g_queues[i].dev = dev;
            spin_unlock(&g_global_lock);
            return;
        }
    }
    spin_unlock(&g_global_lock);
}

static device_state_t *find_device_for_queue(VkQueue queue) {
    if (!queue) return NULL;
    spin_lock(&g_global_lock);
    for (size_t i = 0; i < MAX_QUEUES; i++) {
        if (g_queues[i].queue == queue) {
            device_state_t *d = g_queues[i].dev;
            spin_unlock(&g_global_lock);
            return d;
        }
    }
    spin_unlock(&g_global_lock);
    return NULL;
}

static device_state_t *detach_device(VkDevice device) {
    spin_lock(&g_global_lock);
    device_state_t *found = NULL;
    for (size_t i = 0; i < MAX_DEVICES; i++) {
        if (g_devices[i] && g_devices[i]->device == device) {
            found = g_devices[i];
            g_devices[i] = NULL;
            break;
        }
    }
    if (found) {
        for (size_t i = 0; i < MAX_QUEUES; i++) {
            if (g_queues[i].dev == found) {
                g_queues[i].queue = NULL;
                g_queues[i].dev = NULL;
            }
        }
    }
    spin_unlock(&g_global_lock);
    return found;
}

/* -------------------------------------------------------------------------- */
/* Hooked Vulkan Device Functions                                             */
/* -------------------------------------------------------------------------- */

static void note_stripped_double_wait(VkSemaphore sem) {
    uint64_t n = __atomic_add_fetch(&g_stripped_double_waits, 1, __ATOMIC_RELAXED);
    if (n == 1 || n == 10 || n == 100 || (n % 1000) == 0) {
        vk_log(ANDROID_LOG_WARN,
               "stripped duplicate binary VkSemaphore wait sem=0x%llx (total=%llu)",
               (uint64_t)sem, n);
    }
}

static VkResult haotian_vkCreateSemaphore(
    VkDevice device, const VkSemaphoreCreateInfo *pCreateInfo,
    const void *pAllocator, VkSemaphore *pSemaphore) {
    device_state_t *d = get_or_create_device(device, true);
    if (!d || !d->CreateSemaphore) return -13; /* VK_ERROR_UNKNOWN */
    VkResult res = d->CreateSemaphore(device, pCreateInfo, pAllocator, pSemaphore);
    if (res == VK_SUCCESS && pSemaphore && *pSemaphore) {
        bool track = true;
        if (pCreateInfo) {
            const VkBaseInStructure *p = (const VkBaseInStructure *)pCreateInfo->pNext;
            while (p) {
                if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO) {
                    const VkSemaphoreTypeCreateInfo *st = (const VkSemaphoreTypeCreateInfo *)p;
                    if (st->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) {
                        track = false;
                        break;
                    }
                } else if (p->sType == VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO) {
                    const VkExportSemaphoreCreateInfo *ex = (const VkExportSemaphoreCreateInfo *)p;
                    if ((ex->handleTypes & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT) != 0) {
                        track = false;
                        break;
                    }
                }
                p = p->pNext;
            }
        }
        if (track) {
            spin_lock(&d->lock);
            sem_insert_locked(d, *pSemaphore, SEM_UNSIGNALED);
            spin_unlock(&d->lock);
        }
    }
    return res;
}

static void haotian_vkDestroySemaphore(
    VkDevice device, VkSemaphore semaphore, const void *pAllocator) {
    device_state_t *d = get_or_create_device(device, false);
    if (d && semaphore) {
        spin_lock(&d->lock);
        sem_remove_locked(d, semaphore);
        spin_unlock(&d->lock);
    }
    if (d && d->DestroySemaphore) {
        d->DestroySemaphore(device, semaphore, pAllocator);
    }
}

static void mark_sem_state(device_state_t *d, VkSemaphore sem, uint8_t new_state) {
    if (!d || !sem) return;
    spin_lock(&d->lock);
    sem_entry_t *e = sem_find_locked(d, sem);
    if (e) e->state = new_state;
    spin_unlock(&d->lock);
}

static VkResult haotian_vkAcquireImageANDROID(
    VkDevice device, VkImage image, int nativeFenceFd, VkSemaphore semaphore, VkFence fence) {
    device_state_t *d = get_or_create_device(device, true);
    if (!d || !d->AcquireImageANDROID) return -13;
    VkResult res = d->AcquireImageANDROID(device, image, nativeFenceFd, semaphore, fence);
    if ((res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) && semaphore) {
        mark_sem_state(d, semaphore, SEM_SIGNALED);
    }
    return res;
}

static VkResult haotian_vkAcquireNextImageKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
    VkSemaphore semaphore, VkFence fence, uint32_t *pImageIndex) {
    device_state_t *d = get_or_create_device(device, true);
    if (!d || !d->AcquireNextImageKHR) return -13;
    VkResult res = d->AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
    if ((res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) && semaphore) {
        mark_sem_state(d, semaphore, SEM_SIGNALED);
    }
    return res;
}

static VkResult haotian_vkAcquireNextImage2KHR(
    VkDevice device, const VkAcquireNextImageInfoKHR *pAcquireInfo, uint32_t *pImageIndex) {
    device_state_t *d = get_or_create_device(device, true);
    if (!d || !d->AcquireNextImage2KHR) return -13;
    VkResult res = d->AcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);
    if ((res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) && pAcquireInfo && pAcquireInfo->semaphore) {
        mark_sem_state(d, pAcquireInfo->semaphore, SEM_SIGNALED);
    }
    return res;
}

static VkResult haotian_vkImportSemaphoreFdKHR(
    VkDevice device, const VkImportSemaphoreFdInfoKHR *pImportInfo) {
    device_state_t *d = get_or_create_device(device, true);
    if (!d || !d->ImportSemaphoreFdKHR) return -13;
    VkResult res = d->ImportSemaphoreFdKHR(device, pImportInfo);
    if (res == VK_SUCCESS && pImportInfo && pImportInfo->semaphore) {
        spin_lock(&d->lock);
        if (pImportInfo->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT) {
            sem_remove_locked(d, pImportInfo->semaphore);
        } else {
            sem_entry_t *e = sem_find_locked(d, pImportInfo->semaphore);
            if (e) e->state = SEM_SIGNALED;
        }
        spin_unlock(&d->lock);
    }
    return res;
}

static VkResult haotian_vkGetSemaphoreFdKHR(
    VkDevice device, const VkSemaphoreGetFdInfoKHR *pGetFdInfo, int *pFd) {
    device_state_t *d = get_or_create_device(device, true);
    if (!d || !d->GetSemaphoreFdKHR) return -13;
    VkResult res = d->GetSemaphoreFdKHR(device, pGetFdInfo, pFd);
    if (res == VK_SUCCESS && pGetFdInfo && pGetFdInfo->semaphore) {
        spin_lock(&d->lock);
        if (pGetFdInfo->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT) {
            sem_remove_locked(d, pGetFdInfo->semaphore);
        } else if (pGetFdInfo->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
            sem_entry_t *e = sem_find_locked(d, pGetFdInfo->semaphore);
            if (e) e->state = SEM_CONSUMED;
        }
        spin_unlock(&d->lock);
    }
    return res;
}

static void haotian_vkGetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue) {
    device_state_t *d = get_or_create_device(device, true);
    if (d && d->GetDeviceQueue) {
        d->GetDeviceQueue(device, queueFamilyIndex, queueIndex, pQueue);
        if (pQueue && *pQueue) register_queue(*pQueue, d);
    }
}

static void haotian_vkGetDeviceQueue2(
    VkDevice device, const void *pQueueInfo, VkQueue *pQueue) {
    device_state_t *d = get_or_create_device(device, true);
    if (d && d->GetDeviceQueue2) {
        d->GetDeviceQueue2(device, pQueueInfo, pQueue);
        if (pQueue && *pQueue) register_queue(*pQueue, d);
    }
}

/* Check wait semaphore under d->lock; returns true to KEEP, false to STRIP. */
static inline bool consume_wait_sem_locked(device_state_t *d, VkSemaphore sem) {
    sem_entry_t *e = sem_find_locked(d, sem);
    if (!e) return true; /* timeline or external opaque: untouched */
    if (e->state == SEM_SIGNALED) {
        e->state = SEM_CONSUMED;
        return true;
    }
    if (e->state == SEM_CONSUMED) {
        note_stripped_double_wait(sem);
        return false;
    }
    /* SEM_UNSIGNALED: log first few times to diagnose if any app ever hits it */
    uint64_t u = __atomic_add_fetch(&g_unsignaled_wait_notes, 1, __ATOMIC_RELAXED);
    if (u <= 3) {
        vk_log(ANDROID_LOG_WARN,
               "observed wait on never-signaled binary sem=0x%llx (count=%llu)",
               (uint64_t)sem, u);
    }
    return true;
}

static VkResult haotian_vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence) {
    device_state_t *d = find_device_for_queue(queue);
    if (!d || !d->QueueSubmit) return -13;
    if (submitCount == 0 || !pSubmits) {
        return d->QueueSubmit(queue, submitCount, pSubmits, fence);
    }

    /* Count total waits so we can record keep/strip bitmap under d->lock */
    size_t total_waits = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        total_waits += pSubmits[i].waitSemaphoreCount;
    }

    uint8_t stack_keep[64];
    uint8_t *keep = (total_waits <= sizeof(stack_keep))
                        ? stack_keep
                        : (uint8_t *)malloc(total_waits);
    if (!keep && total_waits > 0) {
        return d->QueueSubmit(queue, submitCount, pSubmits, fence);
    }

    bool any_stripped = false;
    spin_lock(&d->lock);
    size_t wpos = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        const VkSubmitInfo *si = &pSubmits[i];
        for (uint32_t j = 0; j < si->waitSemaphoreCount; j++) {
            bool k = consume_wait_sem_locked(d, si->pWaitSemaphores[j]);
            keep[wpos++] = k ? 1 : 0;
            if (!k) any_stripped = true;
        }
        for (uint32_t k = 0; k < si->signalSemaphoreCount; k++) {
            sem_entry_t *e = sem_find_locked(d, si->pSignalSemaphores[k]);
            if (e) e->state = SEM_SIGNALED;
        }
    }
    spin_unlock(&d->lock);

    if (!any_stripped) {
        if (keep != stack_keep) free(keep);
        return d->QueueSubmit(queue, submitCount, pSubmits, fence);
    }

    /* Slow path (only when illegal duplicate wait was detected): build filtered copy */
    VkSubmitInfo *mod_submits = (VkSubmitInfo *)malloc(submitCount * sizeof(VkSubmitInfo));
    VkSemaphore *mod_sems = total_waits ? (VkSemaphore *)malloc(total_waits * sizeof(VkSemaphore)) : NULL;
    VkFlags *mod_stages = total_waits ? (VkFlags *)malloc(total_waits * sizeof(VkFlags)) : NULL;
    uint64_t *mod_tl_vals = total_waits ? (uint64_t *)malloc(total_waits * sizeof(uint64_t)) : NULL;
    VkTimelineSemaphoreSubmitInfo *mod_tl_infos =
        (VkTimelineSemaphoreSubmitInfo *)calloc(submitCount, sizeof(VkTimelineSemaphoreSubmitInfo));

    if (!mod_submits || (total_waits && (!mod_sems || !mod_stages || !mod_tl_vals)) || !mod_tl_infos) {
        free(mod_submits);
        free(mod_sems);
        free(mod_stages);
        free(mod_tl_vals);
        free(mod_tl_infos);
        if (keep != stack_keep) free(keep);
        return d->QueueSubmit(queue, submitCount, pSubmits, fence);
    }

    wpos = 0;
    size_t out_pos = 0;
    size_t tl_out_pos = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        mod_submits[i] = pSubmits[i];
        uint32_t orig_n = pSubmits[i].waitSemaphoreCount;
        uint32_t kept_n = 0;
        size_t base_out = out_pos;
        for (uint32_t j = 0; j < orig_n; j++) {
            if (keep[wpos + j]) {
                mod_sems[out_pos] = pSubmits[i].pWaitSemaphores[j];
                if (pSubmits[i].pWaitDstStageMask) {
                    mod_stages[out_pos] = pSubmits[i].pWaitDstStageMask[j];
                }
                out_pos++;
                kept_n++;
            }
        }
        if (kept_n != orig_n) {
            mod_submits[i].waitSemaphoreCount = kept_n;
            mod_submits[i].pWaitSemaphores = kept_n ? &mod_sems[base_out] : NULL;
            mod_submits[i].pWaitDstStageMask =
                (kept_n && pSubmits[i].pWaitDstStageMask) ? &mod_stages[base_out] : NULL;

            /* If a VkTimelineSemaphoreSubmitInfo is directly at pNext, keep wait values aligned */
            const VkBaseInStructure *p = (const VkBaseInStructure *)pSubmits[i].pNext;
            if (p && p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                const VkTimelineSemaphoreSubmitInfo *tl = (const VkTimelineSemaphoreSubmitInfo *)p;
                mod_tl_infos[i] = *tl;
                if (tl->waitSemaphoreValueCount == orig_n && tl->pWaitSemaphoreValues) {
                    size_t tl_base = tl_out_pos;
                    for (uint32_t j = 0; j < orig_n; j++) {
                        if (keep[wpos + j]) {
                            mod_tl_vals[tl_out_pos++] = tl->pWaitSemaphoreValues[j];
                        }
                    }
                    mod_tl_infos[i].waitSemaphoreValueCount = kept_n;
                    mod_tl_infos[i].pWaitSemaphoreValues = kept_n ? &mod_tl_vals[tl_base] : NULL;
                    mod_submits[i].pNext = &mod_tl_infos[i];
                }
            }
        }
        wpos += orig_n;
    }

    VkResult res = d->QueueSubmit(queue, submitCount, mod_submits, fence);

    free(mod_submits);
    free(mod_sems);
    free(mod_stages);
    free(mod_tl_vals);
    free(mod_tl_infos);
    if (keep != stack_keep) free(keep);
    return res;
}

static VkResult haotian_queue_submit2_impl(
    PFN_vkQueueSubmit2 real_fn, device_state_t *d,
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits, VkFence fence) {
    if (!d || !real_fn) return -13;
    if (submitCount == 0 || !pSubmits) {
        return real_fn(queue, submitCount, pSubmits, fence);
    }

    size_t total_waits = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        total_waits += pSubmits[i].waitSemaphoreInfoCount;
    }

    uint8_t stack_keep[64];
    uint8_t *keep = (total_waits <= sizeof(stack_keep))
                        ? stack_keep
                        : (uint8_t *)malloc(total_waits);
    if (!keep && total_waits > 0) {
        return real_fn(queue, submitCount, pSubmits, fence);
    }

    bool any_stripped = false;
    spin_lock(&d->lock);
    size_t wpos = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        const VkSubmitInfo2 *si = &pSubmits[i];
        for (uint32_t j = 0; j < si->waitSemaphoreInfoCount; j++) {
            bool k = consume_wait_sem_locked(d, si->pWaitSemaphoreInfos[j].semaphore);
            keep[wpos++] = k ? 1 : 0;
            if (!k) any_stripped = true;
        }
        for (uint32_t k = 0; k < si->signalSemaphoreInfoCount; k++) {
            sem_entry_t *e = sem_find_locked(d, si->pSignalSemaphoreInfos[k].semaphore);
            if (e) e->state = SEM_SIGNALED;
        }
    }
    spin_unlock(&d->lock);

    if (!any_stripped) {
        if (keep != stack_keep) free(keep);
        return real_fn(queue, submitCount, pSubmits, fence);
    }

    VkSubmitInfo2 *mod_submits = (VkSubmitInfo2 *)malloc(submitCount * sizeof(VkSubmitInfo2));
    VkSemaphoreSubmitInfo *mod_waits =
        total_waits ? (VkSemaphoreSubmitInfo *)malloc(total_waits * sizeof(VkSemaphoreSubmitInfo)) : NULL;
    if (!mod_submits || (total_waits && !mod_waits)) {
        free(mod_submits);
        free(mod_waits);
        if (keep != stack_keep) free(keep);
        return real_fn(queue, submitCount, pSubmits, fence);
    }

    wpos = 0;
    size_t out_pos = 0;
    for (uint32_t i = 0; i < submitCount; i++) {
        mod_submits[i] = pSubmits[i];
        uint32_t orig_n = pSubmits[i].waitSemaphoreInfoCount;
        uint32_t kept_n = 0;
        size_t base_out = out_pos;
        for (uint32_t j = 0; j < orig_n; j++) {
            if (keep[wpos + j]) {
                mod_waits[out_pos++] = pSubmits[i].pWaitSemaphoreInfos[j];
                kept_n++;
            }
        }
        if (kept_n != orig_n) {
            mod_submits[i].waitSemaphoreInfoCount = kept_n;
            mod_submits[i].pWaitSemaphoreInfos = kept_n ? &mod_waits[base_out] : NULL;
        }
        wpos += orig_n;
    }

    VkResult res = real_fn(queue, submitCount, mod_submits, fence);
    free(mod_submits);
    free(mod_waits);
    if (keep != stack_keep) free(keep);
    return res;
}

static VkResult haotian_vkQueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits, VkFence fence) {
    device_state_t *d = find_device_for_queue(queue);
    return haotian_queue_submit2_impl(d ? d->QueueSubmit2 : NULL, d, queue, submitCount, pSubmits, fence);
}

static VkResult haotian_vkQueueSubmit2KHR(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2 *pSubmits, VkFence fence) {
    device_state_t *d = find_device_for_queue(queue);
    return haotian_queue_submit2_impl(d ? d->QueueSubmit2KHR : NULL, d, queue, submitCount, pSubmits, fence);
}

static VkResult haotian_vkQueueBindSparse(
    VkQueue queue, uint32_t bindInfoCount, const VkBindSparseInfo *pBindInfo, VkFence fence) {
    device_state_t *d = find_device_for_queue(queue);
    if (!d || !d->QueueBindSparse) return -13;
    if (bindInfoCount > 0 && pBindInfo) {
        spin_lock(&d->lock);
        for (uint32_t i = 0; i < bindInfoCount; i++) {
            for (uint32_t j = 0; j < pBindInfo[i].waitSemaphoreCount; j++) {
                sem_entry_t *e = sem_find_locked(d, pBindInfo[i].pWaitSemaphores[j]);
                if (e && e->state == SEM_SIGNALED) e->state = SEM_CONSUMED;
            }
            for (uint32_t k = 0; k < pBindInfo[i].signalSemaphoreCount; k++) {
                sem_entry_t *e = sem_find_locked(d, pBindInfo[i].pSignalSemaphores[k]);
                if (e) e->state = SEM_SIGNALED;
            }
        }
        spin_unlock(&d->lock);
    }
    return d->QueueBindSparse(queue, bindInfoCount, pBindInfo, fence);
}

static VkResult haotian_vkQueueSignalReleaseImageANDROID(
    VkQueue queue, uint32_t waitSemaphoreCount, const VkSemaphore *pWaitSemaphores,
    VkImage image, int *pNativeFenceFd) {
    device_state_t *d = find_device_for_queue(queue);
    if (!d || !d->QueueSignalReleaseImageANDROID) return -13;
    if (waitSemaphoreCount == 0 || !pWaitSemaphores) {
        return d->QueueSignalReleaseImageANDROID(queue, waitSemaphoreCount, pWaitSemaphores, image, pNativeFenceFd);
    }

    VkSemaphore stack_sems[16];
    VkSemaphore *kept_sems = (waitSemaphoreCount <= 16)
                                 ? stack_sems
                                 : (VkSemaphore *)malloc(waitSemaphoreCount * sizeof(VkSemaphore));
    if (!kept_sems) {
        return d->QueueSignalReleaseImageANDROID(queue, waitSemaphoreCount, pWaitSemaphores, image, pNativeFenceFd);
    }

    uint32_t kept_n = 0;
    spin_lock(&d->lock);
    for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
        if (consume_wait_sem_locked(d, pWaitSemaphores[i])) {
            kept_sems[kept_n++] = pWaitSemaphores[i];
        }
    }
    spin_unlock(&d->lock);

    VkResult res = d->QueueSignalReleaseImageANDROID(
        queue, kept_n, kept_n ? kept_sems : NULL, image, pNativeFenceFd);
    if (kept_sems != stack_sems) free(kept_sems);
    return res;
}

static void haotian_vkDestroyDevice(VkDevice device, const void *pAllocator) {
    device_state_t *d = detach_device(device);
    PFN_vkDestroyDevice fn = d ? d->DestroyDevice : NULL;
    if (d) {
        free(d->entries);
        free(d);
    }
    if (fn) fn(device, pAllocator);
}

/* -------------------------------------------------------------------------- */
/* Dispatch Interception: GetDeviceProcAddr & GetInstanceProcAddr             */
/* -------------------------------------------------------------------------- */

static PFN_vkVoidFunction lookup_device_hook(const char *pName, PFN_vkVoidFunction real_fn) {
    if (!real_fn || !pName) return real_fn;
    if (strcmp(pName, "vkDestroyDevice") == 0)                  return (PFN_vkVoidFunction)haotian_vkDestroyDevice;
    if (strcmp(pName, "vkGetDeviceQueue") == 0)                 return (PFN_vkVoidFunction)haotian_vkGetDeviceQueue;
    if (strcmp(pName, "vkGetDeviceQueue2") == 0)                return (PFN_vkVoidFunction)haotian_vkGetDeviceQueue2;
    if (strcmp(pName, "vkCreateSemaphore") == 0)                return (PFN_vkVoidFunction)haotian_vkCreateSemaphore;
    if (strcmp(pName, "vkDestroySemaphore") == 0)               return (PFN_vkVoidFunction)haotian_vkDestroySemaphore;
    if (strcmp(pName, "vkAcquireImageANDROID") == 0)            return (PFN_vkVoidFunction)haotian_vkAcquireImageANDROID;
    if (strcmp(pName, "vkAcquireNextImageKHR") == 0)            return (PFN_vkVoidFunction)haotian_vkAcquireNextImageKHR;
    if (strcmp(pName, "vkAcquireNextImage2KHR") == 0)           return (PFN_vkVoidFunction)haotian_vkAcquireNextImage2KHR;
    if (strcmp(pName, "vkImportSemaphoreFdKHR") == 0)           return (PFN_vkVoidFunction)haotian_vkImportSemaphoreFdKHR;
    if (strcmp(pName, "vkGetSemaphoreFdKHR") == 0)              return (PFN_vkVoidFunction)haotian_vkGetSemaphoreFdKHR;
    if (strcmp(pName, "vkQueueSubmit") == 0)                    return (PFN_vkVoidFunction)haotian_vkQueueSubmit;
    if (strcmp(pName, "vkQueueSubmit2") == 0)                   return (PFN_vkVoidFunction)haotian_vkQueueSubmit2;
    if (strcmp(pName, "vkQueueSubmit2KHR") == 0)                return (PFN_vkVoidFunction)haotian_vkQueueSubmit2KHR;
    if (strcmp(pName, "vkQueueBindSparse") == 0)                return (PFN_vkVoidFunction)haotian_vkQueueBindSparse;
    if (strcmp(pName, "vkQueueSignalReleaseImageANDROID") == 0) return (PFN_vkVoidFunction)haotian_vkQueueSignalReleaseImageANDROID;
    return real_fn;
}

static PFN_vkVoidFunction haotian_vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return (PFN_vkVoidFunction)haotian_vkGetDeviceProcAddr;
    }
    device_state_t *d = get_or_create_device(device, true);
    PFN_vkGetDeviceProcAddr gdpa = (d && d->gdpa) ? d->gdpa : g_real_gdpa;
    if (!gdpa) return NULL;
    PFN_vkVoidFunction real_fn = gdpa(device, pName);
    return lookup_device_hook(pName, real_fn);
}

static VkResult haotian_vkCreateDevice(
    VkPhysicalDevice physicalDevice, const void *pCreateInfo,
    const void *pAllocator, VkDevice *pDevice) {
    PFN_vkCreateDevice fn = g_real_create_device;
    if (!fn) return -13;
    VkResult res = fn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res == VK_SUCCESS && pDevice && *pDevice) {
        (void)get_or_create_device(*pDevice, true);
    }
    return res;
}

static VkResult haotian_vkCreateInstance(
    const void *pCreateInfo, const void *pAllocator, VkInstance *pInstance) {
    PFN_vkCreateInstance fn = g_real_create_instance;
    if (!fn) return -13;
    VkResult res = fn(pCreateInfo, pAllocator, pInstance);
    if (res == VK_SUCCESS && pInstance && *pInstance && g_real_gipa) {
        PFN_vkGetDeviceProcAddr gdpa =
            (PFN_vkGetDeviceProcAddr)g_real_gipa(*pInstance, "vkGetDeviceProcAddr");
        PFN_vkCreateDevice cd =
            (PFN_vkCreateDevice)g_real_gipa(*pInstance, "vkCreateDevice");
        spin_lock(&g_global_lock);
        if (gdpa) g_real_gdpa = gdpa;
        if (cd) g_real_create_device = cd;
        spin_unlock(&g_global_lock);
    }
    return res;
}

static PFN_vkVoidFunction haotian_GetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (!pName || !g_real_gipa) return NULL;
    if (instance && !g_real_gdpa) {
        PFN_vkGetDeviceProcAddr gdpa =
            (PFN_vkGetDeviceProcAddr)g_real_gipa(instance, "vkGetDeviceProcAddr");
        if (gdpa) {
            spin_lock(&g_global_lock);
            g_real_gdpa = gdpa;
            spin_unlock(&g_global_lock);
        }
    }
    PFN_vkVoidFunction real_fn = g_real_gipa(instance, pName);
    if (!real_fn) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return (PFN_vkVoidFunction)haotian_GetInstanceProcAddr;
    }
    if (strcmp(pName, "vkCreateInstance") == 0) {
        spin_lock(&g_global_lock);
        g_real_create_instance = (PFN_vkCreateInstance)real_fn;
        spin_unlock(&g_global_lock);
        return (PFN_vkVoidFunction)haotian_vkCreateInstance;
    }
    if (strcmp(pName, "vkCreateDevice") == 0) {
        spin_lock(&g_global_lock);
        g_real_create_device = (PFN_vkCreateDevice)real_fn;
        spin_unlock(&g_global_lock);
        return (PFN_vkVoidFunction)haotian_vkCreateDevice;
    }
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        spin_lock(&g_global_lock);
        g_real_gdpa = (PFN_vkGetDeviceProcAddr)real_fn;
        spin_unlock(&g_global_lock);
        return (PFN_vkVoidFunction)haotian_vkGetDeviceProcAddr;
    }
    return lookup_device_hook(pName, real_fn);
}

/* -------------------------------------------------------------------------- */
/* hwvulkan HAL Entry Point (HAL_MODULE_INFO_SYM / "HMI")                     */
/* -------------------------------------------------------------------------- */

typedef struct {
    hwvulkan_device_t dev;
    hwvulkan_device_t *real_dev;
} haotian_hwvulkan_device_t;

static int haotian_hwvulkan_close(hw_device_t *device) {
    if (!device) return 0;
    haotian_hwvulkan_device_t *wrap = (haotian_hwvulkan_device_t *)device;
    int rc = 0;
    if (wrap->real_dev && wrap->real_dev->common.close) {
        rc = wrap->real_dev->common.close(&wrap->real_dev->common);
    }
    free(wrap);
    return rc;
}

static bool load_real_icd_locked(void) {
    if (g_real_hmi) return true;
    const char *path = "/vendor/lib64/hw/vulkan.freedreno.real.so";
    g_real_so = dlopen(path, BIONIC_RTLD_NOW | BIONIC_RTLD_LOCAL);
    if (!g_real_so) {
        vk_log(ANDROID_LOG_ERROR, "dlopen real vulkan.freedreno.real.so failed (%llu/%llu)", 0, 0);
        return false;
    }
    g_real_hmi = (const hwvulkan_module_t *)dlsym(g_real_so, "HMI");
    if (!g_real_hmi || !g_real_hmi->common.methods || !g_real_hmi->common.methods->open) {
        vk_log(ANDROID_LOG_ERROR, "real HMI symbol missing (%llu/%llu)", 0, 0);
        g_real_hmi = NULL;
        return false;
    }
    return true;
}

static int haotian_hwvulkan_open(
    const hw_module_t *module, const char *id, hw_device_t **device) {
    if (!device) return -22; /* -EINVAL */
    spin_lock(&g_global_lock);
    bool ok = load_real_icd_locked();
    const hwvulkan_module_t *real_hmi = g_real_hmi;
    spin_unlock(&g_global_lock);
    if (!ok || !real_hmi) return -19; /* -ENODEV */

    hw_device_t *real_raw = NULL;
    int rc = real_hmi->common.methods->open(&real_hmi->common, id, &real_raw);
    if (rc != 0 || !real_raw) return rc ? rc : -19;

    hwvulkan_device_t *real_dev = (hwvulkan_device_t *)real_raw;
    haotian_hwvulkan_device_t *wrap =
        (haotian_hwvulkan_device_t *)calloc(1, sizeof(haotian_hwvulkan_device_t));
    if (!wrap) {
        if (real_dev->common.close) real_dev->common.close(&real_dev->common);
        return -12; /* -ENOMEM */
    }

    spin_lock(&g_global_lock);
    g_real_gipa = real_dev->GetInstanceProcAddr;
    g_real_create_instance = real_dev->CreateInstance;
    spin_unlock(&g_global_lock);

    wrap->real_dev = real_dev;
    wrap->dev.common.tag = real_dev->common.tag;
    wrap->dev.common.version = real_dev->common.version;
    wrap->dev.common.module = (hw_module_t *)module;
    wrap->dev.common.close = haotian_hwvulkan_close;
    wrap->dev.EnumerateInstanceExtensionProperties = real_dev->EnumerateInstanceExtensionProperties;
    wrap->dev.CreateInstance = haotian_vkCreateInstance;
    wrap->dev.GetInstanceProcAddr = haotian_GetInstanceProcAddr;

    *device = &wrap->dev.common;
    return 0;
}

static hw_module_methods_t g_haotian_methods = {
    .open = haotian_hwvulkan_open,
};

__attribute__((visibility("default")))
hwvulkan_module_t HAL_MODULE_INFO_SYM __asm__("HMI") = {
    .common = {
        .tag = 0x48574d54u, /* HARDWARE_MODULE_TAG ('H','W','M','T') */
        .module_api_version = 0x0001u,
        .hal_api_version = 0x0100u,
        .id = "vulkan",
        .name = "Haotian Mesa Turnip Vulkan ICD Proxy",
        .author = "Haotian Mainline",
        .methods = &g_haotian_methods,
        .dso = NULL,
        .reserved = {0},
    },
};
