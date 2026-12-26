/* Wine Vulkan ICD implementation
 *
 * Copyright 2017 Roderick Colenbrander
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdlib.h>
#include "vulkan_loader.h"
#include "winreg.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

/* For now default to 4 as it felt like a reasonable version feature wise to support.
 * Version 5 adds more extensive version checks. Something to tackle later.
 */
#define WINE_VULKAN_ICD_VERSION 4

static HINSTANCE hinstance;
static BOOL get_device_proc_addr_instance_procs = FALSE;
static struct vulkan_instance_extensions instance_extensions; /* supported client instance extensions */

VkResult WINAPI vkEnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *properties)
{
    TRACE("%p, %p\n", count, properties);

    *count = 0;
    return VK_SUCCESS;
}

static const struct vulkan_func vk_global_dispatch_table[] =
{
    /* These functions must call wine_vk_init_once() before accessing vk_funcs. */
    {"vkCreateInstance", &vkCreateInstance},
    {"vkEnumerateInstanceExtensionProperties", &vkEnumerateInstanceExtensionProperties},
    {"vkEnumerateInstanceLayerProperties", &vkEnumerateInstanceLayerProperties},
    {"vkEnumerateInstanceVersion", &vkEnumerateInstanceVersion},
    {"vkGetInstanceProcAddr", &vkGetInstanceProcAddr},
};

static void *wine_vk_get_global_proc_addr(const char *name)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(vk_global_dispatch_table); i++)
    {
        if (strcmp(name, vk_global_dispatch_table[i].name) == 0)
        {
            TRACE("Found name=%s in global table\n", debugstr_a(name));
            return vk_global_dispatch_table[i].func;
        }
    }
    return NULL;
}

static BOOL is_available_instance_function(VkInstance instance, const char *name)
{
    struct is_available_instance_function_params params = { .instance = instance, .name = name };
    return UNIX_CALL(is_available_instance_function, &params);
}

static BOOL is_available_device_function(VkDevice device, const char *name)
{
    struct is_available_device_function_params params = { .device = device, .name = name };
    return UNIX_CALL(is_available_device_function, &params);
}

static void *vulkan_client_object_create(size_t size)
{
    struct vulkan_client_object *object = calloc(1, size);
    object->loader_magic = VULKAN_ICD_MAGIC_VALUE;
    return object;
}

PFN_vkVoidFunction WINAPI vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    void *func;

    TRACE("%p, %s\n", instance, debugstr_a(name));

    if (!name)
        return NULL;

    /* vkGetInstanceProcAddr can load most Vulkan functions when an instance is passed in, however
     * for a NULL instance it can only load global functions.
     */
    func = wine_vk_get_global_proc_addr(name);
    if (func)
    {
        return func;
    }
    if (!instance)
    {
        WARN("Global function %s not found.\n", debugstr_a(name));
        return NULL;
    }

    if (instance->extensions.has_VK_KHR_win32_surface)
    {
        if (!strcmp(name, "vkCreateWin32SurfaceKHR"))
            return (PFN_vkVoidFunction)vkCreateWin32SurfaceKHR;
        if (!strcmp(name, "vkGetPhysicalDeviceWin32PresentationSupportKHR"))
            return (PFN_vkVoidFunction)vkGetPhysicalDeviceWin32PresentationSupportKHR;
    }

    if (!is_available_instance_function(instance, name))
        return NULL;

    func = wine_vk_get_instance_proc_addr(name);
    if (func) return func;

    func = wine_vk_get_phys_dev_proc_addr(name);
    if (func) return func;

    /* vkGetInstanceProcAddr also loads any children of instance, so device functions as well. */
    func = wine_vk_get_device_proc_addr(name);
    if (func) return func;

    WARN("Unsupported device or instance function: %s.\n", debugstr_a(name));
    return NULL;
}

PFN_vkVoidFunction WINAPI vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    void *func;
    TRACE("%p, %s\n", device, debugstr_a(name));

    /* The spec leaves return value undefined for a NULL device, let's just return NULL. */
    if (!device || !name)
        return NULL;

    if (device->extensions.has_VK_KHR_external_memory_win32)
    {
        if (!strcmp(name, "vkGetMemoryWin32HandleKHR"))
            return (PFN_vkVoidFunction)vkGetMemoryWin32HandleKHR;
        if (!strcmp(name, "vkGetMemoryWin32HandlePropertiesKHR"))
            return (PFN_vkVoidFunction)vkGetMemoryWin32HandlePropertiesKHR;
    }

    if (device->extensions.has_VK_KHR_external_semaphore_win32)
    {
        if (!strcmp(name, "vkGetSemaphoreWin32HandleKHR"))
            return (PFN_vkVoidFunction)vkGetSemaphoreWin32HandleKHR;
        if (!strcmp(name, "vkImportSemaphoreWin32HandleKHR"))
            return (PFN_vkVoidFunction)vkImportSemaphoreWin32HandleKHR;
    }

    if (device->extensions.has_VK_KHR_external_fence_win32)
    {
        if (!strcmp(name, "vkGetFenceWin32HandleKHR"))
            return (PFN_vkVoidFunction)vkGetFenceWin32HandleKHR;
        if (!strcmp(name, "vkImportFenceWin32HandleKHR"))
            return (PFN_vkVoidFunction)vkImportFenceWin32HandleKHR;
    }

    /* Per the spec, we are only supposed to return device functions as in functions
     * for which the first parameter is vkDevice or a child of vkDevice like a
     * vkCommandBuffer or vkQueue.
     * Loader takes care of filtering of extensions which are enabled or not.
     */
    if (is_available_device_function(device, name))
    {
        func = wine_vk_get_device_proc_addr(name);
        if (func)
            return func;
    }

    /* vkGetDeviceProcAddr was intended for loading device and subdevice functions.
     * idTech 6 titles such as Doom and Wolfenstein II, however use it also for
     * loading of instance functions. This is undefined behavior as the specification
     * disallows using any of the returned function pointers outside of device /
     * subdevice objects. The games don't actually use the function pointers and if they
     * did, they would crash as VkInstance / VkPhysicalDevice parameters need unwrapping.
     * Khronos clarified behavior in the Vulkan spec and expects drivers to get updated,
     * however it would require both driver and game fixes.
     * https://github.com/KhronosGroup/Vulkan-LoaderAndValidationLayers/issues/2323
     * https://github.com/KhronosGroup/Vulkan-Docs/issues/655
     */
    if (get_device_proc_addr_instance_procs
        && ((func = wine_vk_get_instance_proc_addr(name))
             || (func = wine_vk_get_phys_dev_proc_addr(name))))
    {
        WARN("Returning instance function %s.\n", debugstr_a(name));
        return func;
    }

    WARN("Unsupported device function: %s.\n", debugstr_a(name));
    return NULL;
}

void * WINAPI vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name)
{
    TRACE("%p, %s\n", instance, debugstr_a(name));

    if (!is_available_instance_function(instance, name))
        return NULL;

    return wine_vk_get_phys_dev_proc_addr(name);
}

void * WINAPI vk_icdGetInstanceProcAddr(VkInstance instance, const char *name)
{
    TRACE("%p, %s\n", instance, debugstr_a(name));

    /* Initial version of the Vulkan ICD spec required vkGetInstanceProcAddr to be
     * exported. vk_icdGetInstanceProcAddr was added later to separate ICD calls from
     * Vulkan API. One of them in our case should forward to the other, so just forward
     * to the older vkGetInstanceProcAddr.
     */
    return vkGetInstanceProcAddr(instance, name);
}

VkResult WINAPI vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *supported_version)
{
    uint32_t req_version;

    TRACE("%p\n", supported_version);

    /* The spec is not clear how to handle this. Mesa drivers don't check, but it
     * is probably best to not explode. VK_INCOMPLETE seems to be the closest value.
     */
    if (!supported_version)
        return VK_INCOMPLETE;

    req_version = *supported_version;
    *supported_version = min(req_version, WINE_VULKAN_ICD_VERSION);
    TRACE("Loader requested ICD version %u, returning %u\n", req_version, *supported_version);

    return VK_SUCCESS;
}

static NTSTATUS WINAPI call_vulkan_debug_report_callback(void *args, ULONG size)
{
    struct wine_vk_debug_report_params *params = args;
    PFN_vkDebugReportCallbackEXT callback = (void *)(UINT_PTR)params->user_callback;
    const char *strings = (char *)(params + 1), *layer = NULL, *message = NULL;
    void *user_data = (void *)(UINT_PTR)params->user_data;
    VkBool32 ret;

    if (params->layer_len) layer = strings;
    strings += params->layer_len;
    if (params->message_len) message = strings;

    ret = callback(params->flags, params->object_type, params->object_handle, params->location,
                   params->code, layer, message, user_data);
    return NtCallbackReturn(&ret, sizeof(ret), STATUS_SUCCESS);
}

static NTSTATUS WINAPI call_vulkan_debug_utils_callback(void *args, ULONG size)
{
    struct wine_vk_debug_utils_params *params = args;
    PFN_vkDebugUtilsMessengerCallbackEXT callback = (void *)(UINT_PTR)params->user_callback;
    void *user_data = (void *)(UINT_PTR)params->user_data;
    VkDeviceAddressBindingCallbackDataEXT address_binding =
    {
        .sType = VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT,
        .flags = params->address_binding.flags,
        .baseAddress = params->address_binding.base_address,
        .size = params->address_binding.size,
        .bindingType = params->address_binding.binding_type,
    };
    VkDebugUtilsMessengerCallbackDataEXT data =
    {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT,
        .flags = params->flags,
        .messageIdNumber = params->message_id_number,
        .queueLabelCount = params->queue_label_count,
        .cmdBufLabelCount = params->cmd_buf_label_count,
        .objectCount = params->object_count,
    };
    VkDebugUtilsObjectNameInfoEXT *objects;
    VkDebugUtilsLabelEXT *labels;
    const char *ptr, *strings;
    VkBool32 ret = VK_FALSE;
    UINT i;

    size = sizeof(*params);
    size += sizeof(struct debug_utils_label) * (data.queueLabelCount + data.cmdBufLabelCount);
    size += sizeof(struct debug_utils_object) * data.objectCount;

    ptr = (char *)(params + 1);
    strings = (char *)params + size;

    if (params->has_address_binding) data.pNext = &address_binding;
    if (params->message_id_name_len) data.pMessageIdName = strings;
    strings += params->message_id_name_len;
    if (params->message_len) data.pMessage = strings;
    strings += params->message_len;

    if ((labels = calloc(data.queueLabelCount + data.cmdBufLabelCount + 1, sizeof(*data.pQueueLabels))) &&
        (objects = calloc(data.objectCount + 1, sizeof(*data.pObjects))))
    {
        for (i = 0; i < data.queueLabelCount + data.cmdBufLabelCount; i++)
        {
            struct debug_utils_label *label = (struct debug_utils_label *)ptr;
            labels[i].sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
            memcpy(labels[i].color, label->color, sizeof(label->color));
            if (label->label_name_len) labels[i].pLabelName = strings;
            strings += label->label_name_len;
            ptr += sizeof(*label);
        }
        if (data.queueLabelCount) data.pQueueLabels = labels;
        labels += data.queueLabelCount;
        if (data.cmdBufLabelCount) data.pCmdBufLabels = labels;

        for (i = 0; i < data.objectCount; i++)
        {
            struct debug_utils_object *object = (struct debug_utils_object *)ptr;
            objects[i].sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
            objects[i].objectType = object->object_type;
            objects[i].objectHandle = object->object_handle;
            if (object->object_name_len) objects[i].pObjectName = strings;
            strings += object->object_name_len;
            ptr += sizeof(*object);
        }
        data.pObjects = objects;

        ret = callback(params->severity, params->message_types, &data, user_data);

        free(objects);
    }
    free(labels);

    return NtCallbackReturn(&ret, sizeof(ret), STATUS_SUCCESS);
}

#ifdef WINE_VK_BATCH
static void batch_init(void);
#endif

static BOOL WINAPI wine_vk_init(INIT_ONCE *once, void *param, void **context)
{
    struct init_params params =
    {
        .call_vulkan_debug_report_callback = (UINT_PTR)call_vulkan_debug_report_callback,
        .call_vulkan_debug_utils_callback = (UINT_PTR)call_vulkan_debug_utils_callback,
        .extensions = &instance_extensions,
    };

#ifdef WINE_VK_BATCH
    batch_init();
#endif
    return !__wine_init_unix_call() && !UNIX_CALL(init, &params);
}

static BOOL  wine_vk_init_once(void)
{
    static INIT_ONCE init_once = INIT_ONCE_STATIC_INIT;

    return InitOnceExecuteOnce(&init_once, wine_vk_init, NULL, NULL);
}

static BOOL is_instance_extension_supported(const char *extension, struct vulkan_instance_extensions *extensions)
{
#define USE_VK_EXT(x) if (!strcmp(extension, #x)) return (extensions->has_ ## x = instance_extensions.has_ ## x);
    ALL_VK_CLIENT_INSTANCE_EXTS
#undef USE_VK_EXT
    WARN("Extension %s is not supported.\n", debugstr_a(extension));
    return FALSE;
}

static BOOL is_device_extension_supported(VkPhysicalDevice physical_device, const char *extension, struct vulkan_device_extensions *extensions)
{
#define USE_VK_EXT(x) if (!strcmp(extension, #x)) return (extensions->has_ ## x = physical_device->extensions.has_ ## x);
    ALL_VK_CLIENT_DEVICE_EXTS
#undef USE_VK_EXT
    WARN("Extension %s is not supported.\n", debugstr_a(extension));
    return FALSE;
}

VkResult WINAPI vkCreateInstance(const VkInstanceCreateInfo *create_info,
        const VkAllocationCallbacks *allocator, VkInstance *ret)
{
    struct vulkan_instance_extensions extensions = {0};
    struct vkCreateInstance_params params;
    const VkApplicationInfo *app_info;
    struct VkInstance_T *instance;
    uint32_t device_count = 8, i;

    TRACE("create_info %p, allocator %p, instance %p\n", create_info, allocator, ret);

    if (!wine_vk_init_once())
        return VK_ERROR_INITIALIZATION_FAILED;

    if ((app_info = create_info->pApplicationInfo))
    {
        TRACE("Application name %s, application version %#x.\n", debugstr_a(app_info->pApplicationName), app_info->applicationVersion);
        TRACE("Engine name %s, engine version %#x.\n", debugstr_a(app_info->pEngineName), app_info->engineVersion);
        TRACE("API version %#x.\n", app_info->apiVersion);

        if (app_info->pEngineName && !strcmp(app_info->pEngineName, "idTech"))
            get_device_proc_addr_instance_procs = TRUE;
    }

    TRACE("Enabling %u client instance extensions\n", create_info->enabledExtensionCount);
    for (uint32_t i = 0; i < create_info->enabledExtensionCount; i++)
    {
        const char *extension = create_info->ppEnabledExtensionNames[i];
        if (!is_instance_extension_supported(extension, &extensions))
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        TRACE("  - %s\n", extension);
    }

    for (;;)
    {
        if (!(instance = vulkan_client_object_create(FIELD_OFFSET(struct VkInstance_T, physical_device[device_count]))))
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        instance->physical_device_count = device_count;
        for (i = 0; i < device_count; i++)
            instance->physical_device[i].obj.loader_magic = VULKAN_ICD_MAGIC_VALUE;
        instance->extensions = extensions;
        *ret = instance;

        params.pCreateInfo = create_info;
        params.pAllocator = allocator;
        params.pInstance = ret;
        UNIX_CALL_CHECKED(vkCreateInstance, &params);
        if (instance->physical_device_count <= device_count)
            break;
        device_count = instance->physical_device_count;
        free(instance);
        *ret = NULL;
    }

    if (params.result)
    {
        free(instance);
        *ret = NULL;
    }
    return params.result;
}

void WINAPI vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
    struct vkDestroyInstance_params params;

    params.instance = instance;
    params.pAllocator = pAllocator;
    UNIX_CALL_CHECKED(vkDestroyInstance, &params);
    free(instance);
}

static VkResult enum_host_instance_extension_properties(const char *layer_name, uint32_t *count,
        VkExtensionProperties **properties)
{
    struct vkEnumerateInstanceExtensionProperties_params params =
    {
        .pLayerName = layer_name,
        .pPropertyCount = count,
    };

    for (;;)
    {
        *properties = params.pProperties;
        UNIX_CALL_CHECKED(vkEnumerateInstanceExtensionProperties, &params);
        if (params.result == VK_INCOMPLETE)
        {
            free(params.pProperties);
            params.pProperties = NULL;
            continue;
        }
        if (params.result || params.pProperties) return params.result;
        params.pProperties = realloc(*properties, *params.pPropertyCount * sizeof(*params.pProperties));
        if (!params.pProperties) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

VkResult WINAPI vkEnumerateInstanceExtensionProperties(const char *layer_name,
        uint32_t *count, VkExtensionProperties *properties)
{
    uint32_t i, len, capacity = properties ? *count : UINT_MAX, host_count = 0;
    struct vulkan_instance_extensions extensions = {0};
    VkExtensionProperties *host_properties;
    VkResult res;

    TRACE("%p, %p, %p\n", layer_name, count, properties);

    if (layer_name)
    {
        WARN("Layer enumeration not supported from ICD.\n");
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    if (!wine_vk_init_once())
    {
        *count = 0;
        return VK_SUCCESS;
    }

    if ((res = enum_host_instance_extension_properties(layer_name, &host_count, &host_properties)))
        goto done;

    TRACE("Client instance extensions:\n");
    for (i = 0, len = 0; i < host_count; i++)
    {
        const char *extension = host_properties[i].extensionName;
        if (!is_instance_extension_supported(extension, &extensions)) continue;
        TRACE("  - %s\n", extension);
        if (len++ < capacity && properties) properties[len - 1] = host_properties[i];
    }
    if (instance_extensions.has_VK_KHR_win32_surface)
    {
        static const VkExtensionProperties VK_KHR_win32_surface = {VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_SPEC_VERSION};
        TRACE("  - VK_KHR_win32_surface\n");
        if (len++ < capacity && properties) properties[len - 1] = VK_KHR_win32_surface;
    }
    res = len > capacity ? VK_INCOMPLETE : VK_SUCCESS;
    *count = min(len, capacity);

done:
    free(host_properties);
    return res;
}

static VkResult enum_host_device_extension_properties(VkPhysicalDevice physical_device, const char *layer_name,
        uint32_t *count, VkExtensionProperties **properties)
{
    struct vkEnumerateDeviceExtensionProperties_params params =
    {
        .physicalDevice = physical_device,
        .pLayerName = layer_name,
        .pPropertyCount = count,
    };

    for (;;)
    {
        *properties = params.pProperties;
        UNIX_CALL_CHECKED(vkEnumerateDeviceExtensionProperties, &params);
        if (params.result == VK_INCOMPLETE)
        {
            free(params.pProperties);
            params.pProperties = NULL;
            continue;
        }
        if (params.result || params.pProperties) return params.result;
        params.pProperties = realloc(*properties, *params.pPropertyCount * sizeof(*params.pProperties));
        if (!params.pProperties) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

VkResult WINAPI vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physical_device, const char *layer_name,
        uint32_t *count, VkExtensionProperties *properties)
{
    uint32_t i, len, capacity = properties ? *count : UINT_MAX, host_count = 0;
    struct vulkan_device_extensions extensions = {0};
    VkExtensionProperties *host_properties;
    VkResult res;

    TRACE("%p, %p, %p, %p\n", physical_device, layer_name, count, properties);

    if (layer_name)
    {
        WARN("Layer enumeration not supported from ICD.\n");
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    if ((res = enum_host_device_extension_properties(physical_device, layer_name, &host_count, &host_properties)))
        goto done;

    TRACE("Client physical device extensions:\n");
    for (i = 0, len = 0; i < host_count; i++)
    {
        const char *extension = host_properties[i].extensionName;
        if (!is_device_extension_supported(physical_device, extension, &extensions)) continue;
        TRACE("  - %s\n", extension);
        if (len++ < capacity && properties) properties[len - 1] = host_properties[i];
    }
    if (physical_device->extensions.has_VK_KHR_external_memory_win32)
    {
        static const VkExtensionProperties VK_KHR_external_memory_win32 = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_WIN32_SPEC_VERSION};
        TRACE("  - VK_KHR_external_memory_win32\n");
        if (len++ < capacity && properties) properties[len - 1] = VK_KHR_external_memory_win32;
    }
    if (physical_device->extensions.has_VK_KHR_external_fence_win32)
    {
        static const VkExtensionProperties VK_KHR_external_fence_win32 = {VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_FENCE_WIN32_SPEC_VERSION};
        TRACE("  - VK_KHR_external_fence_win32\n");
        if (len++ < capacity && properties) properties[len - 1] = VK_KHR_external_fence_win32;
    }
    if (physical_device->extensions.has_VK_KHR_external_semaphore_win32)
    {
        static const VkExtensionProperties VK_KHR_external_semaphore_win32 = {VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_SPEC_VERSION};
        TRACE("  - VK_KHR_external_semaphore_win32\n");
        if (len++ < capacity && properties) properties[len - 1] = VK_KHR_external_semaphore_win32;
    }
    if (physical_device->extensions.has_VK_KHR_win32_keyed_mutex)
    {
        static const VkExtensionProperties VK_KHR_win32_keyed_mutex = {VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME, VK_KHR_WIN32_KEYED_MUTEX_SPEC_VERSION};
        TRACE("  - VK_KHR_win32_keyed_mutex\n");
        if (len++ < capacity && properties) properties[len - 1] = VK_KHR_win32_keyed_mutex;
    }
    res = len > capacity ? VK_INCOMPLETE : VK_SUCCESS;
    *count = min(len, capacity);

done:
    free(host_properties);
    return res;
}

VkResult WINAPI vkEnumerateInstanceVersion(uint32_t *version)
{
    struct vkEnumerateInstanceVersion_params params;

    TRACE("%p\n", version);

    if (!wine_vk_init_once())
    {
        *version = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }

    params.pApiVersion = version;
    UNIX_CALL_CHECKED(vkEnumerateInstanceVersion, &params);
    return params.result;
}

VkResult WINAPI vkCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *create_info,
                               const VkAllocationCallbacks *allocator, VkDevice *ret)
{
    struct vulkan_device_extensions extensions = {0};
    struct vkCreateDevice_params params;
    uint32_t queue_count = 0, i;
    VkDevice device;

    TRACE("Enabling %u client device extensions\n", create_info->enabledExtensionCount);
    for (uint32_t i = 0; i < create_info->enabledExtensionCount; i++)
    {
        const char *extension = create_info->ppEnabledExtensionNames[i];
        if (!is_device_extension_supported(physical_device, extension, &extensions))
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        TRACE("  - %s\n", extension);
    }

    for (i = 0; i < create_info->queueCreateInfoCount; i++)
        queue_count += create_info->pQueueCreateInfos[i].queueCount;
    if (!(device = vulkan_client_object_create(FIELD_OFFSET(struct VkDevice_T, queues[queue_count]))))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (VkQueue queue = device->queues, end = queue + queue_count; queue < end; queue++)
        queue->obj.loader_magic = VULKAN_ICD_MAGIC_VALUE;
    device->extensions = extensions;
    *ret = device;

    params.physicalDevice = physical_device;
    params.pCreateInfo = create_info;
    params.pAllocator = allocator;
    params.pDevice = ret;

    UNIX_CALL_CHECKED(vkCreateDevice, &params);
    if (params.result)
    {
        free(device);
        *ret = NULL;
    }
    return params.result;
}

void WINAPI vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *allocator)
{
    struct vkDestroyDevice_params params;

    params.device = device;
    params.pAllocator = allocator;
    UNIX_CALL_CHECKED(vkDestroyDevice, &params);
    free(device);
}

VkResult WINAPI vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *create_info,
                                    const VkAllocationCallbacks *allocator, VkCommandPool *ret)
{
    struct vkCreateCommandPool_params params;
    struct vk_command_pool *cmd_pool;

    if (!(cmd_pool = vulkan_client_object_create(sizeof(*cmd_pool))))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    list_init(&cmd_pool->command_buffers);

    params.device = device;
    params.pCreateInfo = create_info;
    params.pAllocator = allocator;
    params.pCommandPool = ret;
    params.client_ptr = cmd_pool;
    UNIX_CALL_CHECKED(vkCreateCommandPool, &params);
    if (params.result)
        free(cmd_pool);
    return params.result;
}

void WINAPI vkDestroyCommandPool(VkDevice device, VkCommandPool handle, const VkAllocationCallbacks *allocator)
{
    struct vk_command_pool *cmd_pool = command_pool_from_handle(handle);
    struct vkDestroyCommandPool_params params;
    VkCommandBuffer buffer, cursor;

    if (!cmd_pool)
        return;

    /* The Vulkan spec says:
     *
     * "When a pool is destroyed, all command buffers allocated from the pool are freed."
     */
    LIST_FOR_EACH_ENTRY_SAFE(buffer, cursor, &cmd_pool->command_buffers, struct VkCommandBuffer_T, pool_link)
    {
        vkFreeCommandBuffers(device, handle, 1, &buffer);
    }

    params.device = device;
    params.commandPool = handle;
    params.pAllocator = allocator;
    UNIX_CALL_CHECKED(vkDestroyCommandPool, &params);
    free(cmd_pool);
}

VkResult WINAPI vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *allocate_info,
                                         VkCommandBuffer *buffers)
{
    struct vk_command_pool *pool = command_pool_from_handle(allocate_info->commandPool);
    struct vkAllocateCommandBuffers_params params;
    uint32_t i;

    for (i = 0; i < allocate_info->commandBufferCount; i++)
        buffers[i] = vulkan_client_object_create(sizeof(*buffers[i]));

    params.device = device;
    params.pAllocateInfo = allocate_info;
    params.pCommandBuffers = buffers;
    UNIX_CALL_CHECKED(vkAllocateCommandBuffers, &params);
    if (params.result == VK_SUCCESS)
    {
        for (i = 0; i < allocate_info->commandBufferCount; i++)
            list_add_tail(&pool->command_buffers, &buffers[i]->pool_link);
    }
    else
    {
        for (i = 0; i < allocate_info->commandBufferCount; i++)
        {
            free(buffers[i]);
            buffers[i] = NULL;
        }
    }
    return params.result;
}

void WINAPI vkFreeCommandBuffers(VkDevice device, VkCommandPool cmd_pool, uint32_t count,
                                 const VkCommandBuffer *buffers)
{
    struct vkFreeCommandBuffers_params params;
    uint32_t i;

    params.device = device;
    params.commandPool = cmd_pool;
    params.commandBufferCount = count;
    params.pCommandBuffers = buffers;
    UNIX_CALL_CHECKED(vkFreeCommandBuffers, &params);
    for (i = 0; i < count; i++)
    {
        if (!buffers[i])
            continue;
        list_remove(&buffers[i]->pool_link);
        free(buffers[i]);
    }
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, void *reserved)
{
    TRACE("%p, %lu, %p\n", hinst, reason, reserved);

    switch (reason)
    {
        case DLL_PROCESS_ATTACH:
            hinstance = hinst;
            DisableThreadLibraryCalls(hinst);
            break;
    }
    return TRUE;
}

static const WCHAR winevulkan_json_pathW[] = L"\\winevulkan.json";
static const WCHAR vulkan_driversW[] = L"Software\\Khronos\\Vulkan\\Drivers";

HRESULT WINAPI DllRegisterServer(void)
{
    WCHAR json_path[MAX_PATH];
    HRSRC rsrc;
    const char *data;
    DWORD datalen, written, zero = 0;
    HANDLE file;
    HKEY key;

    /* Create the JSON manifest and registry key to register this ICD with the official Vulkan loader. */
    TRACE("\n");
    rsrc = FindResourceW(hinstance, L"winevulkan_json", (const WCHAR *)RT_RCDATA);
    data = LockResource(LoadResource(hinstance, rsrc));
    datalen = SizeofResource(hinstance, rsrc);

    GetSystemDirectoryW(json_path, ARRAY_SIZE(json_path));
    lstrcatW(json_path, winevulkan_json_pathW);
    file = CreateFileW(json_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        ERR("Unable to create JSON manifest.\n");
        return E_UNEXPECTED;
    }
    WriteFile(file, data, datalen, &written, NULL);
    CloseHandle(file);

    if (!RegCreateKeyExW(HKEY_LOCAL_MACHINE, vulkan_driversW, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL))
    {
        RegSetValueExW(key, json_path, 0, REG_DWORD, (const BYTE *)&zero, sizeof(zero));
        RegCloseKey(key);
    }
    return S_OK;
}

HRESULT WINAPI DllUnregisterServer(void)
{
    WCHAR json_path[MAX_PATH];
    HKEY key;

    /* Remove the JSON manifest and registry key */
    TRACE("\n");
    GetSystemDirectoryW(json_path, ARRAY_SIZE(json_path));
    lstrcatW(json_path, winevulkan_json_pathW);
    DeleteFileW(json_path);

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, vulkan_driversW, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
    {
        RegDeleteValueW(key, json_path);
        RegCloseKey(key);
    }

    return S_OK;
}

#if defined(WINE_VK_BATCH)

/* WinePS4: a program's Vulkan calls, recorded. The vkCmd* calls whose Unix thunk reads the program's data as it
 * is (loader_batch.h, made by WinePS4's scripts/gen-vk-batch.py), template updates, and those with one info
 * structure DXVK uses (record_info below) are written with copies of the arrays they point to, as records of
 * {code, size}, parameters, arrays; wine_vk_batch (vulkan.c) runs them in order.
 *
 * 1. (v01.06) A 32-bit thread's batch: on the PS4 each Unix call of a 32-bit program sets the FS base twice by
 *    system call (about 1.2 us each), and DXVK makes several Vulkan calls a draw. The records go to a buffer of the
 *    thread's, and the next other call of the thread sends it first, in one Unix call.
 * 2. (v01.58) DXVK's command thread (dxvk-cs), in 32-bit and 64-bit programs: its work for a draw is half DXVK's
 *    own and half the driver's, one after the other on one core, and it is the thread a game with many draws waits
 *    for. The records go to a ring that a thread of the Unix side reads: the driver's half runs beside DXVK's. What
 *    is recorded is waited for only by calls that may need it done (stream_needed): a submission, a reset, a
 *    destruction. Only the thread DXVK names dxvk-cs gets one: it ends every command buffer it begins
 *    (vkEndCommandBuffer hands over all of it), and one thread records all. Direct3D 12's and Vulkan's own programs,
 *    which record on several threads, stay as they are.
 *
 * vkEndCommandBuffer then answers VK_SUCCESS; an error of the driver's is given to the next vkQueueSubmit.
 *
 *   WINEPS4_VK_BATCH=0      every call crosses by itself, on its thread (Settings > Diagnostics); 2. is off too
 *   WINEPS4_VK_THREAD=0     without 2.
 *   WINEPS4_VK_DESCRIPTORS=0  vkGetDescriptorEXT always asks the driver (make_descriptor)
 *   WINEPS4_VK_BATCH_LOG=1  every 10 s in wine.log: calls recorded, batches sent, the calls that sent or waited */

#define BATCH_SIZE (256 * 1024)
#define STREAM_RECORD_MAX (64 * 1024)   /* a larger record isn't made: the call runs by itself */
#define STREAM_WAITS 256                /* so many waits of the recording thread itself, */
#define STREAM_WAITS_BYTES (512 * 1024) /* before this much is recorded: it records for itself */
#define STREAM_PAUSE 10000              /* for so many ms */
#define STREAM_PUBLISH 2048             /* bytes recorded until the other thread may see them */
#define STREAM_WAKE (16 * 1024)         /* bytes it has to do before it is woken for them */

#include "loader_batch.h"

DWORD vk_recorder_tls = TLS_OUT_OF_INDEXES;
static BOOL batch_on, stream_on, batch_log;
#ifndef __i386__
static struct vk_recorder batch_none = { .named = TRUE };  /* a 64-bit thread that records nothing */
#endif

static unsigned char batch_kinds[unix_count];  /* the call's place in batch_table + 1; 0: not there */
static unsigned char batch_flags[unix_count];
#define CALL_COMMAND 1      /* records into a command buffer */
#define CALL_INDEPENDENT 2  /* neither reads nor changes what recorded calls do */
#define CALL_DESCRIPTOR 4   /* vkGetDescriptorEXT */
#define CALL_SETS 8         /* DXVK's own descriptor sets (a driver without descriptor buffers): new ones, which no
                             * recorded call has used yet. A command thread needs none of these calls in its order */

/* v01.58: a uniform or storage buffer's descriptor (DXVK asks for one for each constant buffer it binds) is made here
 * when the driver's are known to be its address, its size and a word that is the same for all: no crossing. */
static VkDevice descriptor_device;  /* the device descriptor_word is for */
static unsigned int descriptor_word;
static BOOL descriptors_on;
static LONG descriptors_made;

static struct { struct vk_stream *stream; HANDLE owner; } streams[4];
static volatile LONG stream_count;
static SRWLOCK stream_lock = SRWLOCK_INIT;

static LONG batch_calls, batch_sent, batch_direct, batch_full;
static LONG batch_causes[unix_count], direct_calls[unix_count];
static DWORD batch_log_time;

static BOOL env_is(const char *name, char what)
{
    char value[8];
    DWORD len = GetEnvironmentVariableA(name, value, sizeof(value));

    return len == 1 && value[0] == what;
}

/* (once, before the first call: wine_vk_init) */
static void batch_init(void)
{
    static const char *const independent[] = { "vkGet", "vkEnumerate", "vkCreate", "vkBindBufferMemory",
        "vkBindImageMemory", "vkAllocateMemory", "vkMapMemory", "vkFlushMappedMemoryRanges",
        "vkInvalidateMappedMemoryRanges", "vkWaitSemaphores", "vkWaitForFences", "vkResetQueryPool",
        "vkResetFences", "vkResetEvent", "vkSetEvent", "vkAcquireNextImage", "vkQueuePresent" };
    static const char *const dependent[] = { "vkCreateInstance", "vkCreateDevice", "vkCreateSwapchain" };
    unsigned int i, k;

    batch_on = !env_is("WINEPS4_VK_BATCH", '0');
    batch_log = env_is("WINEPS4_VK_BATCH_LOG", '1');
    if (batch_on && (vk_recorder_tls = TlsAlloc()) == TLS_OUT_OF_INDEXES) batch_on = FALSE;
    stream_on = batch_on && !env_is("WINEPS4_VK_THREAD", '0');

    for (i = 0; i < ARRAY_SIZE(batch_table); i++) batch_kinds[batch_table[i].code] = i + 1;
    for (i = 0; i < unix_count; i++)
    {
        const char *name = unix_call_names[i];

        if (!strncmp(name, "vkCmd", 5)) batch_flags[i] |= CALL_COMMAND;
        for (k = 0; k < ARRAY_SIZE(independent); k++)
            if (!strncmp(name, independent[k], strlen(independent[k]))) batch_flags[i] |= CALL_INDEPENDENT;
        for (k = 0; k < ARRAY_SIZE(dependent); k++)
            if (!strncmp(name, dependent[k], strlen(dependent[k]))) batch_flags[i] &= ~CALL_INDEPENDENT;
    }
    descriptors_on = batch_on && !env_is("WINEPS4_VK_DESCRIPTORS", '0');
    if (descriptors_on) batch_flags[unix_vkGetDescriptorEXT] |= CALL_DESCRIPTOR;
    batch_flags[unix_vkAllocateDescriptorSets] |= CALL_SETS;
    batch_flags[unix_vkUpdateDescriptorSets] |= CALL_SETS;
    batch_flags[unix_vkUpdateDescriptorSetWithTemplate] |= CALL_SETS;
    batch_flags[unix_vkUpdateDescriptorSetWithTemplateKHR] |= CALL_SETS;
    batch_flags[unix_vkBeginCommandBuffer] |= CALL_COMMAND;
    batch_flags[unix_vkEndCommandBuffer] |= CALL_COMMAND;
    if (batch_log)
        MESSAGE("wineps4 vulkan: calls %s, DXVK's command thread's run %s\n", batch_on ? "recorded" : "not recorded (WINEPS4_VK_BATCH=0)",
                stream_on ? "on a thread beside it" : "on it");
}

static inline struct vk_recorder *recorder_get(void)
{
    if (vk_recorder_tls < ARRAY_SIZE(NtCurrentTeb()->TlsSlots)) return NtCurrentTeb()->TlsSlots[vk_recorder_tls];
    return TlsGetValue(vk_recorder_tls);
}

static inline unsigned int batch_align(unsigned int n) { return (n + 7) & ~7u; }

/* (most are a few words long: no call, and loads as wide as the stores were) */
static inline void copy_data(void *dst, const void *src, unsigned int size)
{
    unsigned int i;

    if (size > 128 || (size & 3)) memcpy(dst, src, size);
    else for (i = 0; i < size; i += 4)
    {
        *(UINT32 *)((char *)dst + i) = *(const UINT32 *)((const char *)src + i);
        __asm__ volatile("");  /* (stay a loop) */
    }
}

/* the record's copy of the call's parameters */
static inline void *record_params(struct vk_recorder *b, const void *params, unsigned int size)
{
    char *p = b->pos;

    if ((size_t)(b->limit - p) < batch_align(size)) return NULL;
    copy_data(p, params, size);
    b->pos = p + batch_align(size);
    return p;
}

/* a copy of what *ptr points to, size bytes, in the record; *ptr then points to the copy */
static inline BOOL record_copy(struct vk_recorder *b, const void **ptr, size_t size)
{
    char *p = b->pos;

    if (!*ptr || !size) return TRUE;
    if (size > BATCH_SIZE || (size_t)(b->limit - p) < batch_align(size)) return FALSE;
    copy_data(p, *ptr, size);
    *ptr = p;
    b->pos = p + batch_align(size);
    return TRUE;
}

/* descriptor update templates: the size of the data an update with each reads */
struct template_size { UINT64 handle; unsigned int size; };
static struct template_size template_sizes[4096];  /* open addressing; handle 0: free */
static SRWLOCK template_lock = SRWLOCK_INIT;

static unsigned int template_slot(UINT64 handle)
{
    return (unsigned int)((handle ^ (handle >> 21) ^ (handle >> 42)) * 2654435761u) % ARRAY_SIZE(template_sizes);
}

static unsigned int template_size(UINT64 handle)
{
    unsigned int i, n, size = 0;

    AcquireSRWLockShared(&template_lock);
    for (i = template_slot(handle), n = 0; n < ARRAY_SIZE(template_sizes) && template_sizes[i].handle; n++)
    {
        if (template_sizes[i].handle == handle) { size = template_sizes[i].size; break; }
        i = (i + 1) % ARRAY_SIZE(template_sizes);
    }
    ReleaseSRWLockShared(&template_lock);
    return size;
}

static void template_set(UINT64 handle, unsigned int size)
{
    unsigned int i, n;

    AcquireSRWLockExclusive(&template_lock);
    for (i = template_slot(handle), n = 0; n < ARRAY_SIZE(template_sizes); n++)
    {
        if (!template_sizes[i].handle || template_sizes[i].handle == handle)
        {
            template_sizes[i].handle = handle;
            template_sizes[i].size = size;
            break;
        }
        i = (i + 1) % ARRAY_SIZE(template_sizes);
    }
    ReleaseSRWLockExclusive(&template_lock);
}

static void template_forget(UINT64 handle)
{
    unsigned int i, n;

    /* (kept as a tombstone of size 0: an update with an unknown template crosses by itself) */
    AcquireSRWLockExclusive(&template_lock);
    for (i = template_slot(handle), n = 0; n < ARRAY_SIZE(template_sizes) && template_sizes[i].handle; n++)
    {
        if (template_sizes[i].handle == handle) { template_sizes[i].size = 0; break; }
        i = (i + 1) % ARRAY_SIZE(template_sizes);
    }
    ReleaseSRWLockExclusive(&template_lock);
}

static unsigned int template_data_size(const VkDescriptorUpdateTemplateCreateInfo *info)
{
    unsigned int i, size = 0, end, elem;

    if (!info) return 0;
    for (i = 0; i < info->descriptorUpdateEntryCount; i++)
    {
        const VkDescriptorUpdateTemplateEntry *e = &info->pDescriptorUpdateEntries[i];

        if (!e->descriptorCount) continue;
        switch (e->descriptorType)
        {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            elem = sizeof(VkDescriptorImageInfo);
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            elem = sizeof(VkBufferView);
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            elem = sizeof(VkDescriptorBufferInfo);
            break;
        case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
            end = e->offset + e->descriptorCount;  /* (the count is bytes) */
            if (end > size) size = end;
            continue;
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            elem = sizeof(VkAccelerationStructureKHR);
            break;
        default:
            return 0;  /* (a kind not known here: its updates cross by themselves) */
        }
        end = e->offset + e->stride * (e->descriptorCount - 1) + elem;
        if (end > size) size = end;
    }
    return size;
}

/* the parameters, whose pointer at offset is to an info structure of size bytes, and that; NULL: no room */
static void *record_info(struct vk_recorder *b, const void *params, unsigned int params_size, unsigned int offset, unsigned int size)
{
    char *p = record_params(b, params, params_size);

    if (!p || !record_copy(b, (const void **)(p + offset), size)) return NULL;
    return *(void **)(p + offset);
}

/* what may be chained to a rendering attachment: 0: not that */
static unsigned int chained_size(const VkBaseInStructure *s)
{
    if (s->sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR) return sizeof(VkRenderingAttachmentFlagsInfoKHR);
    if (s->sType == VK_STRUCTURE_TYPE_ATTACHMENT_FEEDBACK_LOOP_INFO_EXT) return sizeof(VkAttachmentFeedbackLoopInfoEXT);
    return 0;
}

static BOOL attachments_known(const VkRenderingAttachmentInfo *a, unsigned int count)
{
    const VkBaseInStructure *s;

    if (a) for (; count; count--, a++)
        for (s = a->pNext; s; s = s->pNext) if (!chained_size(s)) return FALSE;
    return TRUE;
}

static BOOL record_attachments(struct vk_recorder *b, const VkRenderingAttachmentInfo **ptr, unsigned int count)
{
    const void **next;
    unsigned int i;

    if (!record_copy(b, (const void **)ptr, count * sizeof(**ptr))) return FALSE;
    if (*ptr) for (i = 0; i < count; i++)
        for (next = (const void **)&(*ptr)[i].pNext; *next; next = (const void **)&((VkBaseInStructure *)*next)->pNext)
            if (!record_copy(b, next, chained_size(*next))) return FALSE;
    return TRUE;
}

/* nothing chained to any of the structures */
static BOOL plain_array(const void *array, unsigned int count, size_t size)
{
    const char *p = array;

    for (; count; count--, p += size) if (((const VkBaseInStructure *)p)->pNext) return FALSE;
    return TRUE;
}

static int record_dependency(struct vk_recorder *b, const void *params, unsigned int size, unsigned int offset)
{
    VkDependencyInfo *info = *(void *const *)((const char *)params + offset);

    if (!info || info->pNext ||
        !plain_array(info->pMemoryBarriers, info->memoryBarrierCount, sizeof(*info->pMemoryBarriers)) ||
        !plain_array(info->pBufferMemoryBarriers, info->bufferMemoryBarrierCount, sizeof(*info->pBufferMemoryBarriers)) ||
        !plain_array(info->pImageMemoryBarriers, info->imageMemoryBarrierCount, sizeof(*info->pImageMemoryBarriers))) return -1;
    return (info = record_info(b, params, size, offset, sizeof(*info))) &&
           record_copy(b, (const void **)&info->pMemoryBarriers, info->memoryBarrierCount * sizeof(*info->pMemoryBarriers)) &&
           record_copy(b, (const void **)&info->pBufferMemoryBarriers, info->bufferMemoryBarrierCount * sizeof(*info->pBufferMemoryBarriers)) &&
           record_copy(b, (const void **)&info->pImageMemoryBarriers, info->imageMemoryBarrierCount * sizeof(*info->pImageMemoryBarriers));
}

/* An info structure with nothing chained and one array of plain structures: DXVK's copies. 1: recorded; 0: no room;
 * -1: never. (An alias, vkCmdCopyBuffer2KHR, has the same parameters.) */
#define RECORD_INFO_ARRAY(call, member, count, array) \
    { \
        const struct call##_params *in = params; \
        typeof(*in->member) *info = (void *)in->member; \
        if (!info || info->pNext || !plain_array(info->array, info->count, sizeof(*info->array))) return -1; \
        info = record_info(b, params, sizeof(*in), offsetof(struct call##_params, member), sizeof(*info)); \
        return info && record_copy(b, (const void **)&info->array, info->count * sizeof(*info->array)); \
    }

static int record_other(struct vk_recorder *b, unsigned int code, const void *params)
{
    switch (code)
    {
    case unix_vkUpdateDescriptorSetWithTemplate:
    case unix_vkUpdateDescriptorSetWithTemplateKHR:
    {
        const struct vkUpdateDescriptorSetWithTemplate_params *in = params;
        unsigned int size = template_size(in->descriptorUpdateTemplate);
        struct vkUpdateDescriptorSetWithTemplate_params *p;

        C_ASSERT(sizeof(struct vkUpdateDescriptorSetWithTemplate_params) == sizeof(struct vkUpdateDescriptorSetWithTemplateKHR_params));
        if (!size) return -1;
        b->updates = TRUE;
        return (p = record_params(b, params, sizeof(*p))) && record_copy(b, &p->pData, size);
    }
    case unix_vkCmdPushDescriptorSetWithTemplate:
    case unix_vkCmdPushDescriptorSetWithTemplateKHR:
    {
        const struct vkCmdPushDescriptorSetWithTemplate_params *in = params;
        unsigned int size = template_size(in->descriptorUpdateTemplate);
        struct vkCmdPushDescriptorSetWithTemplate_params *p;

        C_ASSERT(sizeof(struct vkCmdPushDescriptorSetWithTemplate_params) == sizeof(struct vkCmdPushDescriptorSetWithTemplateKHR_params));
        if (!size) return -1;
        return (p = record_params(b, params, sizeof(*p))) && record_copy(b, &p->pData, size);
    }
    /* v01.07: DXVK's per-draw calls on the PS4's driver (descriptor buffers), each one info structure that
     * Wine's thunk converts in a 32-bit program: recorded when nothing is chained to it. The thunk converts the
     * copy. */
    case unix_vkCmdSetDescriptorBufferOffsets2EXT:
    {
        const struct vkCmdSetDescriptorBufferOffsets2EXT_params *in = params;
        VkSetDescriptorBufferOffsetsInfoEXT *info;

        if (!in->pSetDescriptorBufferOffsetsInfo || in->pSetDescriptorBufferOffsetsInfo->pNext) return -1;
        return (info = record_info(b, params, sizeof(*in), offsetof(struct vkCmdSetDescriptorBufferOffsets2EXT_params,
                                   pSetDescriptorBufferOffsetsInfo), sizeof(*info))) &&
               record_copy(b, (const void **)&info->pBufferIndices, info->setCount * sizeof(*info->pBufferIndices)) &&
               record_copy(b, (const void **)&info->pOffsets, info->setCount * sizeof(*info->pOffsets));
    }
    case unix_vkCmdPushConstants2:
    case unix_vkCmdPushConstants2KHR:
    {
        const struct vkCmdPushConstants2_params *in = params;
        VkPushConstantsInfo *info;

        if (!in->pPushConstantsInfo || in->pPushConstantsInfo->pNext) return -1;
        return (info = record_info(b, params, sizeof(*in), offsetof(struct vkCmdPushConstants2_params, pPushConstantsInfo),
                                   sizeof(*info))) && record_copy(b, &info->pValues, info->size);
    }
    case unix_vkCmdBindDescriptorSets2:
    case unix_vkCmdBindDescriptorSets2KHR:
    {
        const struct vkCmdBindDescriptorSets2_params *in = params;
        VkBindDescriptorSetsInfo *info;

        if (!in->pBindDescriptorSetsInfo || in->pBindDescriptorSetsInfo->pNext) return -1;
        return (info = record_info(b, params, sizeof(*in), offsetof(struct vkCmdBindDescriptorSets2_params,
                                   pBindDescriptorSetsInfo), sizeof(*info))) &&
               record_copy(b, (const void **)&info->pDescriptorSets, info->descriptorSetCount * sizeof(*info->pDescriptorSets)) &&
               record_copy(b, (const void **)&info->pDynamicOffsets, info->dynamicOffsetCount * sizeof(*info->pDynamicOffsets));
    }
    case unix_vkCmdBindDescriptorBuffersEXT:
    {
        const struct vkCmdBindDescriptorBuffersEXT_params *in = params;
        struct vkCmdBindDescriptorBuffersEXT_params *p;

        if (!plain_array(in->pBindingInfos, in->bufferCount, sizeof(*in->pBindingInfos))) return -1;
        return (p = record_params(b, params, sizeof(*p))) &&
               record_copy(b, (const void **)&p->pBindingInfos, p->bufferCount * sizeof(*p->pBindingInfos));
    }
    case unix_vkCmdSetSampleMaskEXT:
    {
        struct vkCmdSetSampleMaskEXT_params *p = record_params(b, params, sizeof(*p));

        return p && record_copy(b, (const void **)&p->pSampleMask, (p->samples + 31) / 32 * sizeof(*p->pSampleMask));
    }
    case unix_vkCmdSetDepthBias2EXT:
    {
        const struct vkCmdSetDepthBias2EXT_params *in = params;
        const VkBaseInStructure *next = in->pDepthBiasInfo ? in->pDepthBiasInfo->pNext : NULL;
        VkDepthBiasInfoEXT *info;

        /* (v01.58: with the representation Direct3D 9 needs chained, as DXVK does) */
        if (!in->pDepthBiasInfo || (next && (next->pNext || next->sType != VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT)))
            return -1;
        return (info = record_info(b, params, sizeof(*in), offsetof(struct vkCmdSetDepthBias2EXT_params, pDepthBiasInfo),
                                   sizeof(*info))) &&
               record_copy(b, &info->pNext, sizeof(VkDepthBiasRepresentationInfoEXT));
    }
    /* v01.58: the calls around the draws, which sent GTA IV's batches */
    case unix_vkCmdPipelineBarrier2:
    case unix_vkCmdPipelineBarrier2KHR:
        return record_dependency(b, params, sizeof(struct vkCmdPipelineBarrier2_params),
                                 offsetof(struct vkCmdPipelineBarrier2_params, pDependencyInfo));
    case unix_vkCmdSetEvent2:
    case unix_vkCmdSetEvent2KHR:
        return record_dependency(b, params, sizeof(struct vkCmdSetEvent2_params),
                                 offsetof(struct vkCmdSetEvent2_params, pDependencyInfo));
    case unix_vkCmdBeginRendering:
    case unix_vkCmdBeginRenderingKHR:
    {
        const struct vkCmdBeginRendering_params *in = params;
        VkRenderingInfo *info = (void *)in->pRenderingInfo;

        if (!info || info->pNext || !attachments_known(info->pColorAttachments, info->colorAttachmentCount) ||
            !attachments_known(info->pDepthAttachment, 1) || !attachments_known(info->pStencilAttachment, 1)) return -1;
        return (info = record_info(b, params, sizeof(*in), offsetof(struct vkCmdBeginRendering_params, pRenderingInfo),
                                   sizeof(*info))) &&
               record_attachments(b, &info->pColorAttachments, info->colorAttachmentCount) &&
               record_attachments(b, &info->pDepthAttachment, 1) && record_attachments(b, &info->pStencilAttachment, 1);
    }
    case unix_vkCmdCopyBuffer2:
    case unix_vkCmdCopyBuffer2KHR:
        RECORD_INFO_ARRAY(vkCmdCopyBuffer2, pCopyBufferInfo, regionCount, pRegions)
    case unix_vkCmdCopyImage2:
    case unix_vkCmdCopyImage2KHR:
        RECORD_INFO_ARRAY(vkCmdCopyImage2, pCopyImageInfo, regionCount, pRegions)
    case unix_vkCmdCopyBufferToImage2:
    case unix_vkCmdCopyBufferToImage2KHR:
        RECORD_INFO_ARRAY(vkCmdCopyBufferToImage2, pCopyBufferToImageInfo, regionCount, pRegions)
    case unix_vkCmdCopyImageToBuffer2:
    case unix_vkCmdCopyImageToBuffer2KHR:
        RECORD_INFO_ARRAY(vkCmdCopyImageToBuffer2, pCopyImageToBufferInfo, regionCount, pRegions)
    case unix_vkCmdBlitImage2:
    case unix_vkCmdBlitImage2KHR:
        RECORD_INFO_ARRAY(vkCmdBlitImage2, pBlitImageInfo, regionCount, pRegions)
    case unix_vkCmdResolveImage2:
    case unix_vkCmdResolveImage2KHR:
        RECORD_INFO_ARRAY(vkCmdResolveImage2, pResolveImageInfo, regionCount, pRegions)
    case unix_vkBeginCommandBuffer:
    {
        const struct vkBeginCommandBuffer_params *in = params;

        if (!b->stream || !in->pBeginInfo || in->pBeginInfo->pNext || in->pBeginInfo->pInheritanceInfo) return -1;
        return record_info(b, params, sizeof(*in), offsetof(struct vkBeginCommandBuffer_params, pBeginInfo),
                           sizeof(*in->pBeginInfo)) != NULL;
    }
    case unix_vkEndCommandBuffer:
        if (!b->stream) return -1;
        return record_params(b, params, sizeof(struct vkEndCommandBuffer_params)) != NULL;
    default:
        return -1;
    }
}

/* 1: recorded; 0: no room; -1: never recorded */
static int batch_record(struct vk_recorder *b, unsigned int code, const void *params)
{
    const unsigned int kind = batch_kinds[code];
    unsigned int *header;
    int ret = 1;

    b->start = b->pos;
    if (b->limit - b->pos < 8) return 0;
    b->pos += 8;
    if (kind)
    {
        const struct batch_call *call = &batch_table[kind - 1];
        char *p = record_params(b, params, call->size);
        unsigned int i;

        if (!p) ret = 0;
        else for (i = 0; i < call->arrays; i++)
        {
            const struct batch_array *a = &call->array[i];
            size_t size = a->size;

            if (a->count & BATCH_COUNT64)
            {
                UINT64 count = *(const UINT64 *)(p + (a->count & ~BATCH_COUNT64));

                if (count > BATCH_SIZE) { ret = -1; break; }
                size *= count;
            }
            else if (a->count)
            {
                unsigned int count = *(const unsigned int *)(p + a->count);

                if (count > BATCH_SIZE) { ret = -1; break; }
                size *= count;
            }
            if (!record_copy(b, (const void **)(p + a->pointer), size)) { ret = 0; break; }
        }
    }
    else ret = record_other(b, code, params);

    if (ret != 1)
    {
        b->pos = b->start;  /* (nothing of it kept) */
        return ret;
    }
    header = (unsigned int *)b->start;
    header[0] = code;
    header[1] = b->pos - b->start;
    return 1;
}

static void batch_log_now(void)
{
    LONG causes[unix_count];
    unsigned int i, k, top[8] = {0}, first = 0, second = 0;
    char text[768];
    int len;

    for (i = 0; i < unix_count; i++)
        if (direct_calls[i] > direct_calls[first]) { second = first; first = i; }
        else if (i != first && direct_calls[i] > direct_calls[second]) second = i;
    memcpy(causes, batch_causes, sizeof(causes));
    memset(batch_causes, 0, sizeof(batch_causes));
    for (k = 0; k < ARRAY_SIZE(top); k++)
    {
        top[k] = unix_count;
        for (i = 0; i < unix_count; i++)
            if (causes[i] > 0 && (top[k] == unix_count || causes[i] > causes[top[k]])) top[k] = i;
        if (top[k] == unix_count) break;
        causes[top[k]] = -causes[top[k]];  /* (taken: negative) */
    }
    len = snprintf(text, sizeof(text), "wineps4 vulkan: the last 10 s: %ld calls recorded, sent in %ld batches (%ld because full); "
                   "%ld crossed by themselves (%s %ld, %s %ld), %ld descriptors made; sent or waited for by:", batch_calls, batch_sent,
                   batch_full, batch_direct, unix_call_names[first], direct_calls[first], unix_call_names[second],
                   direct_calls[second], descriptors_made);
    memset(direct_calls, 0, sizeof(direct_calls));
    for (k = 0; k < ARRAY_SIZE(top) && top[k] != unix_count && len < (int)sizeof(text) - 64; k++)
        len += snprintf(text + len, sizeof(text) - len, " %s %ld", unix_call_names[top[k]], -causes[top[k]]);
    MESSAGE("%s\n", text);
    batch_calls = batch_sent = batch_direct = batch_full = descriptors_made = 0;
}

static void batch_note(unsigned int cause)
{
    DWORD now = GetTickCount();

    if (cause < unix_count) batch_causes[cause]++;
    else batch_full++;
    if (now - batch_log_time >= 10000)
    {
        if (batch_log_time) batch_log_now();
        batch_log_time = now;
    }
}

static void batch_unix(unsigned int op, const void *data, unsigned int size)
{
    struct vk_batch_params params = { data, size, op };

    WINE_UNIX_CALL(unix_wine_vk_batch, &params);
    if (batch_log) batch_sent++;
}

/* (with the log on every call is counted, in wine_vk_call) */
static inline void set_quick(struct vk_recorder *b)
{
    if (batch_log) b->quick = b->pos;
    else if (b->stream && (size_t)(b->limit - b->sent) > STREAM_PUBLISH) b->quick = b->sent + STREAM_PUBLISH;
    else b->quick = b->limit;
    if (b->quick < b->pos) b->quick = b->pos;
}

/* what the thread's own batch holds goes to the driver, here */
static void batch_flush(struct vk_recorder *b, unsigned int cause)
{
    if (b->pos == b->buf) return;
    batch_unix(VK_BATCH_RUN, b->buf, b->pos - b->buf);
    b->pos = b->buf;
    b->updates = FALSE;
    set_quick(b);
    if (batch_log) batch_note(cause);
}

/* The other thread may see what is recorded so far. all: it is to do it now; else it is woken for some at a time. */
static void stream_publish(struct vk_recorder *b, BOOL all)
{
    struct vk_stream *s = b->stream;
    unsigned int ahead;

    if (b->pos != b->sent)
    {
        b->head += b->pos - b->sent;
        b->sent = b->pos;
        InterlockedExchange((LONG *)&s->published, b->head);  /* (before asleep is read) */
        set_quick(b);
    }
    if (!*(volatile UINT32 *)&s->asleep) return;
    ahead = b->head - *(volatile UINT32 *)&s->done;
    if (ahead >= STREAM_WAKE || (all && ahead)) batch_unix(VK_STREAM_WAKE, s, 0);
}

/* until it has done everything before position */
static void stream_wait(struct vk_stream *s, unsigned int position, unsigned int cause)
{
    if ((int)(*(volatile UINT32 *)&s->done - position) >= 0) return;
    batch_unix(VK_STREAM_WAIT, s, position);
    if (batch_log) batch_note(cause);
}

/* room for STREAM_RECORD_MAX bytes in one piece */
static void stream_room(struct vk_recorder *b)
{
    struct vk_stream *s = b->stream;
    char *ring = (char *)s + VK_STREAM_HEAD;
    unsigned int left, need = STREAM_RECORD_MAX, position;

    if (b->pos == ring + VK_STREAM_SIZE)
    {
        stream_publish(b, FALSE);
        b->pos = b->sent = ring;
    }
    left = ring + VK_STREAM_SIZE - b->pos;  /* (a multiple of 8) */
    if (left < need) need += left;
    position = b->head + (b->pos - b->sent) + need - VK_STREAM_SIZE;
    if ((int)(*(volatile UINT32 *)&s->done - position) < 0)
    {
        stream_publish(b, TRUE);
        stream_wait(s, b->head - VK_STREAM_SIZE / 2, unix_count);  /* (half of it at once) */
    }
    if (left < STREAM_RECORD_MAX)
    {
        ((unsigned int *)b->pos)[0] = VK_STREAM_SKIP;
        ((unsigned int *)b->pos)[1] = left;
        b->pos += left;
        stream_publish(b, FALSE);
        b->pos = b->sent = ring;
        left = VK_STREAM_SIZE;
    }
    need = VK_STREAM_SIZE - (b->head + (b->pos - b->sent) - *(volatile UINT32 *)&s->done);
    b->limit = b->pos + min(left, need);
    set_quick(b);
}

static BOOL is_dxvk_cs(void)
{
    struct { THREAD_NAME_INFORMATION info; WCHAR text[32]; } name;

    if (NtQueryInformationThread(GetCurrentThread(), ThreadNameInformation, &name, sizeof(name), NULL)) return FALSE;
    return name.info.ThreadName.Length == 7 * sizeof(WCHAR) && !wcsncmp(name.info.ThreadName.Buffer, L"dxvk-cs", 7);
}

/* the thread records to s from here on */
static void stream_use(struct vk_recorder *b, struct vk_stream *s)
{
    free(b->buf);  /* (empty: this is no recorded call) */
    b->buf = NULL;
    b->stream = s;
    b->paused = NULL;
    b->head = b->waits_head = s->published;
    b->waits = 0;
    b->pos = b->sent = b->limit = b->quick = (char *)s + VK_STREAM_HEAD + (b->head & (VK_STREAM_SIZE - 1));
}

/* DXVK's command thread begins its first command buffer: a stream for it. (Another device's thread has its own; one
 * whose thread ended is used again.) */
static void stream_claim(struct vk_recorder *b)
{
    struct vk_stream *s;
    HANDLE thread;
    unsigned int i;

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread, SYNCHRONIZE, FALSE, 0)) return;
    AcquireSRWLockExclusive(&stream_lock);
    for (i = 0; i < ARRAY_SIZE(streams); i++)
        if (!streams[i].stream || !WaitForSingleObject(streams[i].owner, 0)) break;
    if (i < ARRAY_SIZE(streams) && !(s = streams[i].stream) &&
        (s = VirtualAlloc(NULL, VK_STREAM_HEAD + VK_STREAM_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))
    {
        batch_unix(VK_STREAM_START, s, 0);
        if (!s->started)
        {
            VirtualFree(s, 0, MEM_RELEASE);
            s = NULL;
        }
    }
    if (i == ARRAY_SIZE(streams) || !s)
    {
        ReleaseSRWLockExclusive(&stream_lock);
        CloseHandle(thread);
        return;
    }
    if (streams[i].owner) CloseHandle(streams[i].owner);
    streams[i].stream = s;
    streams[i].owner = thread;
    if (stream_count <= i) InterlockedExchange(&stream_count, i + 1);
    ReleaseSRWLockExclusive(&stream_lock);

    s->error = 0;
    stream_use(b, s);
}

/* before a thread's vkBeginCommandBuffer */
static void recorder_begin(struct vk_recorder *b)
{
    if (!b->named)
    {
        b->named = TRUE;
        if (!stream_on || !is_dxvk_cs()) return;
        batch_flush(b, unix_vkBeginCommandBuffer);
        stream_claim(b);
    }
    else if (b->paused && (int)(GetTickCount() - b->resume) >= 0)
    {
        batch_flush(b, unix_vkBeginCommandBuffer);
        stream_use(b, b->paused);
    }
}

/* The recording thread makes a call that has to come after what it recorded: the other thread is to finish. If that
 * happens after every few calls, two threads are slower than one (each time both sleep and wake): then it does
 * all itself for a while (a game's loading may be such a time, and the game after it not). */
static void stream_ordered(struct vk_recorder *b, unsigned int cause)
{
    struct vk_stream *s = b->stream;

    static BOOL told;

    stream_publish(b, TRUE);
    if (*(volatile UINT32 *)&s->done == b->head) return;
    if (b->head - b->waits_head >= STREAM_WAITS_BYTES)
    {
        b->waits = 0;
        b->waits_head = b->head;
    }
    if (++b->waits < STREAM_WAITS) return;
    stream_wait(s, b->head, cause);
    if (!told || batch_log)
        MESSAGE("wineps4 vulkan: DXVK's command thread had to wait %u times in %u KB (now for %s): for %u s it does all itself\n",
                b->waits, (b->head - b->waits_head) / 1024, unix_call_names[cause], STREAM_PAUSE / 1000);
    told = TRUE;
#ifdef __i386__
    if (!(b->buf = malloc(BATCH_SIZE))) return;  /* (goes on as before) */
#endif
    b->stream = NULL;
    b->paused = s;
    b->resume = GetTickCount() + STREAM_PAUSE;
    b->pos = b->buf;
#ifdef __i386__
    b->limit = b->buf + BATCH_SIZE;
    set_quick(b);
#else
    b->quick = b->limit = NULL;  /* (nothing is recorded) */
#endif
}

/* a thread's first recordable call */
static struct vk_recorder *batch_make(unsigned int code)
{
    struct vk_recorder *b = NULL;
#ifdef __i386__
    if (!(b = calloc(1, sizeof(*b)))) return NULL;
    if (!(b->buf = malloc(BATCH_SIZE)))
    {
        free(b);
        return NULL;
    }
    b->pos = b->buf;
    b->limit = b->buf + BATCH_SIZE;
    set_quick(b);
#else
    if (code != unix_vkBeginCommandBuffer) return NULL;  /* (its name may not be set yet) */
    if (!stream_on || !is_dxvk_cs() || !(b = calloc(1, sizeof(*b)))) b = &batch_none;  /* (recorder_begin does the rest) */
#endif
    TlsSetValue(vk_recorder_tls, b);  /* (kept for the thread's life: winevulkan takes no thread detach) */
    return b;
}

/* until what was recorded to the command buffer is done (what isn't published yet can't be waited for: only the
 * thread that records it could) */
static inline void command_buffer_wait(VkCommandBuffer buffer, unsigned int cause)
{
    struct vk_stream *s = buffer->stream;
    unsigned int published;

    if (!s) return;
    published = *(volatile UINT32 *)&s->published;
    stream_wait(s, (int)(buffer->position - published) > 0 ? published : buffer->position, cause);
    buffer->stream = NULL;  /* (a buffer no one records to again: positions wrap, and it would look unfinished) */
}

/* Before a call that may need what was recorded: it is done. A submission and a pool's reset need their own command
 * buffers only: the command thread is some lists further already. FALSE: the driver found an error in it */
static BOOL stream_needed(unsigned int code, const void *params)
{
    unsigned int i, k;
    BOOL ret = TRUE;

    switch (code)
    {
    case unix_vkQueueSubmit:
    {
        const struct vkQueueSubmit_params *p = params;

        for (i = 0; i < p->submitCount; i++) for (k = 0; k < p->pSubmits[i].commandBufferCount; k++)
            command_buffer_wait(p->pSubmits[i].pCommandBuffers[k], code);
        break;
    }
    case unix_vkQueueSubmit2:
    case unix_vkQueueSubmit2KHR:
    {
        const struct vkQueueSubmit2_params *p = params;

        C_ASSERT(sizeof(struct vkQueueSubmit2_params) == sizeof(struct vkQueueSubmit2KHR_params));
        for (i = 0; i < p->submitCount; i++) for (k = 0; k < p->pSubmits[i].commandBufferInfoCount; k++)
            command_buffer_wait(p->pSubmits[i].pCommandBufferInfos[k].commandBuffer, code);
        break;
    }
    case unix_vkResetCommandPool:
    {
        const struct vkResetCommandPool_params *p = params;
        struct vk_command_pool *pool = command_pool_from_handle(p->commandPool);
        VkCommandBuffer buffer;

        LIST_FOR_EACH_ENTRY(buffer, &pool->command_buffers, struct VkCommandBuffer_T, pool_link)
            command_buffer_wait(buffer, code);
        break;
    }
    default:
        for (i = 0; i < stream_count; i++)
            stream_wait(streams[i].stream, *(volatile UINT32 *)&streams[i].stream->published, code);
        break;
    }
    for (i = 0; i < stream_count; i++) if (streams[i].stream->error) ret = FALSE;
    return ret;
}

/* vkGetDescriptorEXT; FALSE: the driver has to */
static BOOL make_descriptor(const struct vkGetDescriptorEXT_params *params)
{
    const VkDescriptorGetInfoEXT *info = params->pDescriptorInfo;
    const VkDescriptorAddressInfoEXT *buffer;
    UINT32 *d = params->pDescriptor;

    if (info->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && info->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) return FALSE;
    if (params->device != descriptor_device)
    {
        struct vk_descriptor_word word = { (UINT_PTR)params->device };

        if (descriptor_device) return FALSE;  /* (a second device) */
        AcquireSRWLockExclusive(&stream_lock);
        if (!descriptor_device && descriptors_on)
        {
            batch_unix(VK_DESCRIPTOR_WORD, &word, 0);
            if (!(descriptor_word = word.word))  /* (not this driver's) */
            {
                descriptors_on = FALSE;
                batch_flags[unix_vkGetDescriptorEXT] &= ~CALL_DESCRIPTOR;
            }
            else InterlockedExchangePointer((void **)&descriptor_device, params->device);
        }
        ReleaseSRWLockExclusive(&stream_lock);
        if (params->device != descriptor_device) return FALSE;
    }
    /* (as radv_GetDescriptorEXT: no buffer, or no address: a descriptor of zeroes) */
    if (params->dataSize != 16 || info->pNext || !(buffer = info->data.pUniformBuffer) || !buffer->address || buffer->pNext)
        return FALSE;
    d[0] = buffer->address;
    d[1] = (buffer->address >> 32) & 0xffff;
    d[2] = (buffer->range + 3) & ~3u;
    d[3] = descriptor_word;
    if (batch_log) descriptors_made++;
    return TRUE;
}

static VkResult stream_error(void)
{
    unsigned int i;

    for (i = 0; i < stream_count; i++) if (streams[i].stream->error) return streams[i].stream->error;
    return VK_ERROR_UNKNOWN;
}

NTSTATUS wine_vk_call(unsigned int code, void *params)
{
    NTSTATUS status;

    if (batch_on)
    {
        struct vk_recorder *b = recorder_get();
        unsigned int flags = batch_flags[code];

        if ((flags & CALL_DESCRIPTOR) && make_descriptor(params)) return STATUS_SUCCESS;
        if (!b) b = batch_make(code);
        if (b && code == unix_vkBeginCommandBuffer) recorder_begin(b);
        if (b && b->limit)
        {
            int ret;

            if (code == unix_vkBeginCommandBuffer && b->stream)
            {
                VkCommandBuffer buffer = ((struct vkBeginCommandBuffer_params *)params)->commandBuffer;

                buffer->stream = b->stream;
                buffer->position = b->head + (b->pos - b->sent) + VK_STREAM_SIZE;  /* (all of it, until its end) */
            }
            if ((flags & CALL_SETS) && b->stream) ret = -1;
            else if (!(ret = batch_record(b, code, params)))
            {
                if (b->stream) stream_room(b);
                else batch_flush(b, unix_count);
                ret = batch_record(b, code, params);
            }
            if (ret == 1)
            {
                if (batch_log) batch_calls++;
                if (!b->stream) return STATUS_SUCCESS;
                if (code == unix_vkEndCommandBuffer)
                {
                    VkCommandBuffer buffer = ((struct vkEndCommandBuffer_params *)params)->commandBuffer;

                    ((struct vkEndCommandBuffer_params *)params)->result = VK_SUCCESS;
                    buffer->stream = b->stream;
                    buffer->position = b->head + (b->pos - b->sent);
                    stream_publish(b, TRUE);
                    return STATUS_SUCCESS;
                }
                if (code == unix_vkBeginCommandBuffer) ((struct vkBeginCommandBuffer_params *)params)->result = VK_SUCCESS;
                /* (or no room left for a quick one) */
                if (b->sent + STREAM_PUBLISH - b->pos < 128) stream_publish(b, FALSE);
                return STATUS_SUCCESS;
            }
            if ((flags & CALL_SETS) && b->stream) flags |= CALL_INDEPENDENT;
            if (!(flags & CALL_INDEPENDENT) || b->updates)
            {
                if (b->stream) stream_ordered(b, code);
                else batch_flush(b, code);
            }
        }
        if (batch_log) { batch_direct++; direct_calls[code]++; }
        /* (another thread's own command buffers are none of the streams') */
        if (stream_count && !(flags & CALL_INDEPENDENT) && (!(flags & CALL_COMMAND) || (b && b->stream)) &&
            !stream_needed(code, params))
        {
            if (code == unix_vkQueueSubmit) { ((struct vkQueueSubmit_params *)params)->result = stream_error(); return STATUS_SUCCESS; }
            if (code == unix_vkQueueSubmit2) { ((struct vkQueueSubmit2_params *)params)->result = stream_error(); return STATUS_SUCCESS; }
            if (code == unix_vkQueueSubmit2KHR) { ((struct vkQueueSubmit2KHR_params *)params)->result = stream_error(); return STATUS_SUCCESS; }
        }
    }

    if (code == unix_vkDestroyDevice && ((struct vkDestroyDevice_params *)params)->device == descriptor_device)
        descriptor_device = NULL;
    if (code == unix_vkDestroyDescriptorUpdateTemplate || code == unix_vkDestroyDescriptorUpdateTemplateKHR)
        template_forget(((struct vkDestroyDescriptorUpdateTemplate_params *)params)->descriptorUpdateTemplate);
    status = WINE_UNIX_CALL(code, params);
    if ((code == unix_vkCreateDescriptorUpdateTemplate || code == unix_vkCreateDescriptorUpdateTemplateKHR) && !status)
    {
        struct vkCreateDescriptorUpdateTemplate_params *p = params;

        C_ASSERT(sizeof(struct vkCreateDescriptorUpdateTemplate_params) == sizeof(struct vkCreateDescriptorUpdateTemplateKHR_params));
        if (p->result == VK_SUCCESS && p->pDescriptorUpdateTemplate)
            template_set(*p->pDescriptorUpdateTemplate, template_data_size(p->pCreateInfo));
    }
    return status;
}

#endif  /* WINE_VK_BATCH */
