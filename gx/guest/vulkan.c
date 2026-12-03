/*
 * vulkan.c - libvulkan.so.1 for the guest: the host's Vulkan (OunceVK's NVK on
 * the Switch 2), for Firefox's WebGPU (wgpu).
 *
 * Built with hostlib.c, whose thunks (gxvk*) reach the host. What the loader's
 * entry points return are the host's functions: each gets a stub here (code
 * the guest may call, see hostlib.c), by its address, as the same name is
 * another function for an instance and for a device.
 *
 * Hidden from the guest: the extensions by which the driver calls back into
 * the program (gx_hostcall cannot), those that hand out file descriptors (the
 * host's are not the guest's), and the windows' (the guest has none of the
 * host's: what is drawn is read back).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void (*fn_t)(void);

/* vulkan_core.h's, as little of it as is needed. */
typedef int32_t VkResult;
typedef struct {
	char name[256];
	uint32_t version;
} ext_t;
#define VK_SUCCESS 0
#define VK_INCOMPLETE 5
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)

/* The thunks (hostlib.c, GX_LIST). */
fn_t gxvkGetInstanceProcAddr(void *instance, const char *name);
fn_t gxvkGetDeviceProcAddr(void *device, const char *name);
VkResult gxvkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *count, ext_t *props);
VkResult gxvkEnumerateDeviceExtensionProperties(void *dev, const char *layer, uint32_t *count, ext_t *props);
VkResult gxvkEnumerateInstanceLayerProperties(uint32_t *count, void *props);

extern __attribute__((visibility("hidden"))) void *gx_hostcall_entry;

#define STUBS 1024
#define STUB_SIZE 20
__attribute__((visibility("hidden"))) void *gxvk_slots[STUBS];
extern const char gxvk_stubs[] __attribute__((visibility("hidden")));
__asm__(".text\n"
	".balign 4\n"
	".hidden gxvk_stubs\n"
	"gxvk_stubs:\n"
	".set gxvk_offset, 0\n"
	".rept 1024\n"
	"	adrp x16, gxvk_slots + gxvk_offset\n"
	"	ldr x16, [x16, :lo12:gxvk_slots + gxvk_offset]\n"
	"	adrp x17, gx_hostcall_entry\n"
	"	ldr x17, [x17, :lo12:gx_hostcall_entry]\n"
	"	br x17\n"
	".set gxvk_offset, gxvk_offset + 8\n"
	".endr\n");

static pthread_mutex_t stub_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t stub_count;

static fn_t stub_for(fn_t fn)
{
	size_t i;

	if (!fn)
		return NULL;
	pthread_mutex_lock(&stub_lock);
	for (i = 0; i < stub_count && gxvk_slots[i] != (void *)fn; i++)
		;
	if (i == stub_count) {
		if (i < STUBS)
			__atomic_store_n(&gxvk_slots[stub_count++], (void *)fn, __ATOMIC_RELEASE);
		else
			i = STUBS;
	}
	pthread_mutex_unlock(&stub_lock);
	return i < STUBS ? (fn_t)(gxvk_stubs + i * STUB_SIZE) : NULL;
}

static int hidden(const char *name)
{
	static const char *const parts[] = {
		"VK_EXT_debug_", "VK_EXT_device_memory_report", "_surface", "_swapchain", "_display",
		"_fd", "dma_buf", "drm_format_modifier", "external_memory_host", "VK_EXT_physical_device_drm",
	};

	for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
		if (strstr(name, parts[i]))
			return 1;
	return 0;
}

/* The two calls' way: how many, then them. */
static VkResult hand_out(ext_t *all, uint32_t n, uint32_t *count, ext_t *props)
{
	uint32_t kept = 0, room = props ? *count : 0;

	for (uint32_t i = 0; i < n; i++) {
		if (hidden(all[i].name))
			continue;
		if (props && kept < room)
			props[kept] = all[i];
		kept++;
	}
	free(all);
	*count = props && kept > room ? room : kept;
	return props && kept > room ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult vkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *count, ext_t *props)
{
	uint32_t n = 0;
	ext_t *all;
	VkResult r;

	if (layer)
		return gxvkEnumerateInstanceExtensionProperties(layer, count, props);
	r = gxvkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
	if (r)
		return r;
	all = calloc(n + 1, sizeof(*all));
	if (!all)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	r = gxvkEnumerateInstanceExtensionProperties(NULL, &n, all);
	if (r < 0) {
		free(all);
		return r;
	}
	return hand_out(all, n, count, props);
}

VkResult vkEnumerateDeviceExtensionProperties(void *dev, const char *layer, uint32_t *count, ext_t *props)
{
	uint32_t n = 0;
	ext_t *all;
	VkResult r;

	if (layer)
		return gxvkEnumerateDeviceExtensionProperties(dev, layer, count, props);
	r = gxvkEnumerateDeviceExtensionProperties(dev, NULL, &n, NULL);
	if (r)
		return r;
	all = calloc(n + 1, sizeof(*all));
	if (!all)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	r = gxvkEnumerateDeviceExtensionProperties(dev, NULL, &n, all);
	if (r < 0) {
		free(all);
		return r;
	}
	return hand_out(all, n, count, props);
}

VkResult vkEnumerateInstanceLayerProperties(uint32_t *count, void *props)
{
	(void)props;
	*count = 0;
	return VK_SUCCESS;
}

fn_t vkGetDeviceProcAddr(void *device, const char *name);

fn_t vkGetInstanceProcAddr(void *instance, const char *name)
{
	if (!name)
		return NULL;
	if (!strcmp(name, "vkGetInstanceProcAddr"))
		return (fn_t)vkGetInstanceProcAddr;
	if (!strcmp(name, "vkGetDeviceProcAddr"))
		return (fn_t)vkGetDeviceProcAddr;
	if (!strcmp(name, "vkEnumerateInstanceExtensionProperties"))
		return (fn_t)vkEnumerateInstanceExtensionProperties;
	if (!strcmp(name, "vkEnumerateInstanceLayerProperties"))
		return (fn_t)vkEnumerateInstanceLayerProperties;
	if (!strcmp(name, "vkEnumerateDeviceExtensionProperties"))
		return (fn_t)vkEnumerateDeviceExtensionProperties;
	return stub_for(gxvkGetInstanceProcAddr(instance, name));
}

fn_t vkGetDeviceProcAddr(void *device, const char *name)
{
	if (!name)
		return NULL;
	if (!strcmp(name, "vkGetDeviceProcAddr"))
		return (fn_t)vkGetDeviceProcAddr;
	return stub_for(gxvkGetDeviceProcAddr(device, name));
}
