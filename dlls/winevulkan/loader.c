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

static BOOL WINAPI wine_vk_init(INIT_ONCE *once, void *param, void **context)
{
    struct init_params params =
    {
        .call_vulkan_debug_report_callback = (UINT_PTR)call_vulkan_debug_report_callback,
        .call_vulkan_debug_utils_callback = (UINT_PTR)call_vulkan_debug_utils_callback,
        .extensions = &instance_extensions,
    };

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
    NTSTATUS status;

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
        status = UNIX_CALL(vkCreateInstance, &params);
        assert(!status);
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
    NTSTATUS status;

    params.instance = instance;
    params.pAllocator = pAllocator;
    status = UNIX_CALL(vkDestroyInstance, &params);
    assert(!status);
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
    NTSTATUS status;

    for (;;)
    {
        *properties = params.pProperties;
        status = UNIX_CALL(vkEnumerateInstanceExtensionProperties, &params);
        assert(!status && "vkEnumerateInstanceExtensionProperties");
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
    NTSTATUS status;

    for (;;)
    {
        *properties = params.pProperties;
        status = UNIX_CALL(vkEnumerateDeviceExtensionProperties, &params);
        assert(!status && "vkEnumerateDeviceExtensionProperties");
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
    NTSTATUS status;

    TRACE("%p\n", version);

    if (!wine_vk_init_once())
    {
        *version = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }

    params.pApiVersion = version;
    status = UNIX_CALL(vkEnumerateInstanceVersion, &params);
    assert(!status);
    return params.result;
}

VkResult WINAPI vkCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *create_info,
                               const VkAllocationCallbacks *allocator, VkDevice *ret)
{
    struct vulkan_device_extensions extensions = {0};
    struct vkCreateDevice_params params;
    uint32_t queue_count = 0, i;
    VkDevice device;
    NTSTATUS status;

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

    status = UNIX_CALL(vkCreateDevice, &params);
    assert(!status);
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
    NTSTATUS status;

    params.device = device;
    params.pAllocator = allocator;
    status = UNIX_CALL(vkDestroyDevice, &params);
    assert(!status);
    free(device);
}

VkResult WINAPI vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *create_info,
                                    const VkAllocationCallbacks *allocator, VkCommandPool *ret)
{
    struct vkCreateCommandPool_params params;
    struct vk_command_pool *cmd_pool;
    NTSTATUS status;

    if (!(cmd_pool = vulkan_client_object_create(sizeof(*cmd_pool))))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    list_init(&cmd_pool->command_buffers);

    params.device = device;
    params.pCreateInfo = create_info;
    params.pAllocator = allocator;
    params.pCommandPool = ret;
    params.client_ptr = cmd_pool;
    status = UNIX_CALL(vkCreateCommandPool, &params);
    assert(!status);
    if (params.result)
        free(cmd_pool);
    return params.result;
}

void WINAPI vkDestroyCommandPool(VkDevice device, VkCommandPool handle, const VkAllocationCallbacks *allocator)
{
    struct vk_command_pool *cmd_pool = command_pool_from_handle(handle);
    struct vkDestroyCommandPool_params params;
    VkCommandBuffer buffer, cursor;
    NTSTATUS status;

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
    status = UNIX_CALL(vkDestroyCommandPool, &params);
    assert(!status);
    free(cmd_pool);
}

VkResult WINAPI vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *allocate_info,
                                         VkCommandBuffer *buffers)
{
    struct vk_command_pool *pool = command_pool_from_handle(allocate_info->commandPool);
    struct vkAllocateCommandBuffers_params params;
    NTSTATUS status;
    uint32_t i;

    for (i = 0; i < allocate_info->commandBufferCount; i++)
        buffers[i] = vulkan_client_object_create(sizeof(*buffers[i]));

    params.device = device;
    params.pAllocateInfo = allocate_info;
    params.pCommandBuffers = buffers;
    status = UNIX_CALL(vkAllocateCommandBuffers, &params);
    assert(!status);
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
    NTSTATUS status;
    uint32_t i;

    params.device = device;
    params.commandPool = cmd_pool;
    params.commandBufferCount = count;
    params.pCommandBuffers = buffers;
    status = UNIX_CALL(vkFreeCommandBuffers, &params);
    assert(!status);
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

#if defined(__i386__) && !defined(WINE_UNIX_LIB)

/* WinePS4 (v01.06): a 32-bit program's Vulkan calls, batched. On the PS4 each Unix call of a 32-bit program
 * sets the FS base twice by system call (about 1.2 us each: the CPU's wrfsbase is off and the kernel has no
 * user LDT), and DXVK makes several Vulkan calls a draw: GTA IV's submit thread spent two thirds of its time
 * crossing. The vkCmd* calls whose Unix thunk reads the program's data as it is (loader_batch.h, made by
 * WinePS4's scripts/gen-vk-batch.py), and template updates, are recorded with copies of the arrays they point
 * to in a buffer of the thread's, and the next other call of the thread first sends the buffer in one Unix
 * call (wine_vk_batch, vulkan.c), which runs them in order. A command buffer is always ended
 * (vkEndCommandBuffer: not batched) on the thread that recorded it, before it is submitted.
 *
 *   WINEPS4_VK_BATCH=0      every call crosses by itself, as before (Settings > Diagnostics)
 *   WINEPS4_VK_BATCH_LOG=1  every 10 s in wine.log: calls batched, batches sent, the calls that sent them */

#define BATCH_SIZE (256 * 1024)

struct batch
{
    char *buf;
    unsigned int used;   /* bytes recorded */
    unsigned int start;  /* the record being written */
};

static DWORD batch_tls = TLS_OUT_OF_INDEXES;
static int batch_on = -1;  /* -1: not read yet */
static int batch_log;
static LONG batch_calls, batch_sent, batch_direct;
static LONG batch_causes[unix_count];
static DWORD batch_log_time;

static void batch_init(void)
{
    char value[8];
    DWORD len;

    len = GetEnvironmentVariableA("WINEPS4_VK_BATCH", value, sizeof(value));
    batch_on = !(len == 1 && value[0] == '0');
    len = GetEnvironmentVariableA("WINEPS4_VK_BATCH_LOG", value, sizeof(value));
    batch_log = len == 1 && value[0] == '1';
    if (batch_on && (batch_tls = TlsAlloc()) == TLS_OUT_OF_INDEXES) batch_on = 0;
    if (batch_log) MESSAGE("wineps4 vulkan: 32-bit calls %s\n", batch_on ? "batched" : "not batched (WINEPS4_VK_BATCH=0)");
}

static struct batch *batch_get(void)
{
    struct batch *b = TlsGetValue(batch_tls);

    if (b) return b;
    if (!(b = calloc(1, sizeof(*b))) || !(b->buf = malloc(BATCH_SIZE)))
    {
        free(b);
        return NULL;
    }
    TlsSetValue(batch_tls, b);  /* (kept for the thread's life: winevulkan takes no thread detach) */
    return b;
}

static inline unsigned int batch_align(unsigned int n) { return (n + 7) & ~7u; }

/* the record's copy of the call's parameters (loader_batch.h) */
static void *batch_params(const void *params, unsigned int size)
{
    struct batch *b = TlsGetValue(batch_tls);
    void *p;

    if (b->used + batch_align(size) > BATCH_SIZE) return NULL;
    p = b->buf + b->used;
    memcpy(p, params, size);
    b->used += batch_align(size);
    return p;
}

/* a copy of what *ptr points to, size bytes, in the record; *ptr then points to the copy */
static BOOL batch_copy(const void **ptr, size_t size)
{
    struct batch *b = TlsGetValue(batch_tls);

    if (!*ptr || !size) return TRUE;
    if (size > BATCH_SIZE || b->used + batch_align(size) > BATCH_SIZE) return FALSE;
    memcpy(b->buf + b->used, *ptr, size);
    *ptr = b->buf + b->used;
    b->used += batch_align(size);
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

#include "loader_batch.h"

/* 1: recorded; 0: no room; -1: never batched */
static int batch_record(struct batch *b, unsigned int code, const void *params)
{
    unsigned int *header;
    int ret;

    if (b->used + 8 > BATCH_SIZE) return 0;
    b->start = b->used;
    b->used += 8;
    switch (code)
    {
    case unix_vkUpdateDescriptorSetWithTemplate:
    {
        const struct vkUpdateDescriptorSetWithTemplate_params *in = params;
        unsigned int size = template_size(in->descriptorUpdateTemplate);
        struct vkUpdateDescriptorSetWithTemplate_params *p;

        if (!size) { ret = -1; break; }
        ret = (p = batch_params(params, sizeof(*p))) && batch_copy(&p->pData, size);
        break;
    }
    case unix_vkCmdPushDescriptorSetWithTemplate:
    case unix_vkCmdPushDescriptorSetWithTemplateKHR:
    {
        const struct vkCmdPushDescriptorSetWithTemplate_params *in = params;
        unsigned int size = template_size(in->descriptorUpdateTemplate);
        struct vkCmdPushDescriptorSetWithTemplate_params *p;

        C_ASSERT(sizeof(struct vkCmdPushDescriptorSetWithTemplate_params) == sizeof(struct vkCmdPushDescriptorSetWithTemplateKHR_params));
        if (!size) { ret = -1; break; }
        ret = (p = batch_params(params, sizeof(*p))) && batch_copy(&p->pData, size);
        break;
    }
    /* v01.07: DXVK's per-draw calls on the PS4's driver (descriptor buffers), each one info structure that
     * Wine's thunk converts: batched when nothing is chained to it (v01.06's log: 200,000 a 10 s each sent a
     * batch of its own). The thunk converts the copy when the batch runs. */
    case unix_vkCmdSetDescriptorBufferOffsets2EXT:
    {
        const struct vkCmdSetDescriptorBufferOffsets2EXT_params *in = params;
        struct vkCmdSetDescriptorBufferOffsets2EXT_params *p;
        VkSetDescriptorBufferOffsetsInfoEXT *info;

        if (!in->pSetDescriptorBufferOffsetsInfo || in->pSetDescriptorBufferOffsetsInfo->pNext) { ret = -1; break; }
        if (!(p = batch_params(params, sizeof(*p))) ||
            !batch_copy((const void **)&p->pSetDescriptorBufferOffsetsInfo, sizeof(*info))) { ret = 0; break; }
        info = (VkSetDescriptorBufferOffsetsInfoEXT *)p->pSetDescriptorBufferOffsetsInfo;
        ret = batch_copy((const void **)&info->pBufferIndices, info->setCount * sizeof(*info->pBufferIndices)) &&
              batch_copy((const void **)&info->pOffsets, info->setCount * sizeof(*info->pOffsets));
        break;
    }
    case unix_vkCmdPushConstants2:
    case unix_vkCmdPushConstants2KHR:
    {
        const struct vkCmdPushConstants2_params *in = params;
        struct vkCmdPushConstants2_params *p;
        VkPushConstantsInfo *info;

        C_ASSERT(sizeof(struct vkCmdPushConstants2_params) == sizeof(struct vkCmdPushConstants2KHR_params));
        if (!in->pPushConstantsInfo || in->pPushConstantsInfo->pNext) { ret = -1; break; }
        if (!(p = batch_params(params, sizeof(*p))) ||
            !batch_copy((const void **)&p->pPushConstantsInfo, sizeof(*info))) { ret = 0; break; }
        info = (VkPushConstantsInfo *)p->pPushConstantsInfo;
        ret = batch_copy(&info->pValues, info->size);
        break;
    }
    case unix_vkCmdSetDepthBias2EXT:
    {
        const struct vkCmdSetDepthBias2EXT_params *in = params;
        struct vkCmdSetDepthBias2EXT_params *p;

        if (!in->pDepthBiasInfo || in->pDepthBiasInfo->pNext) { ret = -1; break; }
        ret = (p = batch_params(params, sizeof(*p))) &&
              batch_copy((const void **)&p->pDepthBiasInfo, sizeof(*p->pDepthBiasInfo));
        break;
    }
    default:
        ret = batch_record_generated(code, params);
        break;
    }
    if (ret != 1)
    {
        b->used = b->start;  /* (nothing of it kept) */
        return ret;
    }
    header = (unsigned int *)(b->buf + b->start);
    header[0] = code;
    header[1] = b->used - b->start;
    return 1;
}

static void batch_log_now(void)
{
    LONG causes[unix_count];
    unsigned int i, k, top[6] = {0};
    char text[512];
    int len;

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
    len = snprintf(text, sizeof(text), "wineps4 vulkan: the last 10 s: %ld calls batched, sent in %ld batches; %ld "
                   "crossed by themselves; batches sent by:", batch_calls, batch_sent, batch_direct);
    for (k = 0; k < ARRAY_SIZE(top) && top[k] != unix_count && len < (int)sizeof(text) - 64; k++)
        len += snprintf(text + len, sizeof(text) - len, " %s %ld", unix_call_names[top[k]], -causes[top[k]]);
    MESSAGE("%s\n", text);
    batch_calls = batch_sent = batch_direct = 0;
}

static void batch_flush(struct batch *b, unsigned int cause)
{
    struct { const void *data; unsigned int size; } params;

    if (!b || !b->used) return;
    params.data = b->buf;
    params.size = b->used;
    WINE_UNIX_CALL(unix_wine_vk_batch, &params);
    b->used = 0;
    if (batch_log)
    {
        DWORD now = GetTickCount();

        batch_sent++;
        if (cause < unix_count) batch_causes[cause]++;
        if (now - batch_log_time >= 10000)
        {
            if (batch_log_time) batch_log_now();
            batch_log_time = now;
        }
    }
}

NTSTATUS wine_vk_call(unsigned int code, void *params)
{
    struct batch *b = NULL;
    NTSTATUS status;
    int ret;

    if (batch_on == -1) batch_init();
    if (batch_on && (b = batch_get()))
    {
        if ((ret = batch_record(b, code, params)) == 0)
        {
            batch_flush(b, unix_count);  /* (full: sent, and tried once more) */
            ret = batch_record(b, code, params);
        }
        if (ret == 1)
        {
            if (batch_log) batch_calls++;
            return STATUS_SUCCESS;
        }
        batch_flush(b, code);
        if (batch_log) batch_direct++;
    }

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

#endif  /* __i386__ */
