/* Wine Vulkan ICD private data structures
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

#ifndef __WINE_VULKAN_LOADER_H
#define __WINE_VULKAN_LOADER_H

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include <stdarg.h>
#include <stdlib.h>
#include <assert.h>
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ntuser.h"
#include "wine/debug.h"
#include "wine/vulkan.h"
#include "wine/vulkan_driver.h"
#include "wine/unixlib.h"
#include "wine/list.h"

#include "loader_thunks.h"

/* Magic value defined by Vulkan ICD / Loader spec */
#define VULKAN_ICD_MAGIC_VALUE 0x01CDC0DE

struct vk_command_pool
{
    struct vulkan_client_object obj;
    struct list command_buffers;
};

static inline struct vk_command_pool *command_pool_from_handle(VkCommandPool handle)
{
    return (struct vk_command_pool *)(uintptr_t)handle;
}

#if (defined(__i386__) || defined(__x86_64__)) && !defined(__arm64ec__) && !defined(WINE_UNIX_LIB)
#define WINE_VK_BATCH
#endif

struct VkCommandBuffer_T
{
    struct vulkan_client_object obj;
    struct list pool_link;
#ifdef WINE_VK_BATCH
    /* WinePS4: the stream it was recorded to last, and what of that has to be done before it can be submitted or
     * reset (loader.c) */
    struct vk_stream *stream;
    unsigned int position;
#endif
};

struct vulkan_func
{
    const char *name;
    void *func;
};

void *wine_vk_get_device_proc_addr(const char *name);
void *wine_vk_get_phys_dev_proc_addr(const char *name);
void *wine_vk_get_instance_proc_addr(const char *name);

struct init_params
{
    UINT64 call_vulkan_debug_report_callback;
    UINT64 call_vulkan_debug_utils_callback;
    struct vulkan_instance_extensions *extensions;
};

/* debug callbacks params */

struct debug_utils_label
{
    UINT32 label_name_len;
    float color[4];
};

struct debug_utils_object
{
    UINT32 object_type;
    UINT64 object_handle;
    UINT32 object_name_len;
};

struct debug_device_address_binding
{
    UINT32 flags;
    UINT64 base_address;
    UINT64 size;
    UINT32 binding_type;
};

struct wine_vk_debug_utils_params
{
    struct dispatch_callback_params dispatch;
    UINT64 user_callback; /* client pointer */
    UINT64 user_data; /* client pointer */

    UINT32 severity;
    UINT32 message_types;
    UINT32 flags;
    UINT32 message_id_number;

    UINT32 message_id_name_len;
    UINT32 message_len;
    UINT32 queue_label_count;
    UINT32 cmd_buf_label_count;
    UINT32 object_count;

    UINT8 has_address_binding;
    struct debug_device_address_binding address_binding;
};

struct wine_vk_debug_report_params
{
    struct dispatch_callback_params dispatch;
    UINT64 user_callback; /* client pointer */
    UINT64 user_data; /* client pointer */

    UINT32 flags;
    UINT32 object_type;
    UINT64 object_handle;
    UINT64 location;
    UINT32 code;
    UINT32 layer_len;
    UINT32 message_len;
};

struct is_available_instance_function_params
{
    VkInstance instance;
    const char *name;
};

struct is_available_device_function_params
{
    VkDevice device;
    const char *name;
};

/* WinePS4: recorded calls (loader.c), and what the thread that runs DXVK's shares with the one that records them */
enum vk_batch_op
{
    VK_BATCH_RUN,     /* data, size: records */
    VK_STREAM_START,  /* data: a struct vk_stream; started says whether there is a thread now */
    VK_STREAM_WAKE,
    VK_STREAM_WAIT,   /* size: the position */
    VK_DESCRIPTOR_WORD, /* data: a struct vk_descriptor_word to fill in */
};

struct vk_batch_params
{
    const void *data;
    UINT32 size;
    UINT32 op;
};

#define VK_STREAM_HEAD 4096         /* the ring comes after the structure */
#define VK_STREAM_SIZE (512 * 1024) /* (a power of two) */
#define VK_STREAM_SKIP 0xffffffff   /* a record's code: nothing, to the ring's end */

struct vk_descriptor_word  /* (the same for 32-bit programs) */
{
    UINT64 device;
    UINT32 word;    /* the last of a buffer descriptor's four; 0: they aren't what loader.c would make */
};

struct vk_stream  /* (the same for 32-bit programs; positions count bytes and wrap; each side's own cache lines) */
{
    UINT64 thread;
    UINT32 started;
    UINT32 error;          /* the first VkResult vkEndCommandBuffer failed with */
    UINT32 pad0[12];
    UINT32 published;      /* the recording thread's: records before it are whole */
    UINT32 pad1[15];
    UINT32 done;           /* the other's: records before it were run */
    UINT32 asleep;
    UINT32 pad2[14];
    UINT32 waiting;        /* threads that wait, and the first position one waits for */
    UINT32 wait_position;
};

#ifdef WINE_VK_BATCH
NTSTATUS wine_vk_call(unsigned int code, void *params);

/* The parameters are pushed as words just before: loads and stores of 16 bytes would wait for those to reach the
 * cache. (The thunks with float parameters stay out of it: without SSE they would go through the x87 unit, which
 * needs room on its stack and changes signalling NaNs.) */
#if defined(__i386__) && defined(__clang__)
#define VK_WORDS_BEGIN _Pragma("clang attribute push(__attribute__((target(\"no-sse\"))), apply_to = function)")
#define VK_WORDS_END   _Pragma("clang attribute pop")
#else
#define VK_WORDS_BEGIN
#define VK_WORDS_END
#endif

VK_WORDS_BEGIN

struct vk_recorder
{
    char *pos;                 /* where the next record goes */
    char *quick;               /* up to here a record needs nothing but to be written */
    char *limit;               /* the end of the room there */
    char *start;               /* the record being written */
    char *sent;                /* a stream: what is before it the other thread may see */
    char *buf;                 /* a batch of the thread's own */
    struct vk_stream *stream;
    unsigned int head;         /* the stream's position at sent */
    unsigned int waits;        /* how often the recording thread itself had to wait, */
    unsigned int waits_head;   /* and what was recorded when that count began */
    BOOL named;                /* its name was looked at */
    BOOL updates;              /* the batch has descriptor sets' updates, which another thread may count on */
    struct vk_stream *paused;  /* its stream, which it doesn't use until resume (GetTickCount) */
    unsigned int resume;
};

extern DWORD vk_recorder_tls;  /* the thread's struct vk_recorder */

static inline struct vk_recorder *vk_recorder_get(void)
{
    TEB *teb;

    if (vk_recorder_tls >= ARRAY_SIZE(teb->TlsSlots)) return NULL;
    /* (NtCurrentTeb, which isn't inlined into code without SSE) */
#ifdef __i386__
    __asm__("movl %%fs:0x18,%0" : "=r" (teb));
#else
    teb = NtCurrentTeb();
#endif
    return teb->TlsSlots[vk_recorder_tls];
}

/* The calls of every draw, recorded where they are made (the compiler keeps the parameters in registers); FALSE:
 * wine_vk_call does all of it, the same records. */
static inline char *vk_record_begin(unsigned int code, unsigned int size)
{
    struct vk_recorder *b = vk_recorder_get();
    char *p;

    size = (size + 8 + 7) & ~7u;
    if (!b || b->quick - b->pos < (INT_PTR)size) return NULL;
    p = b->pos;
    ((UINT32 *)p)[0] = code;
    ((UINT32 *)p)[1] = size;
    b->pos = p + size;
    return p + 8;
}

static inline BOOL vk_record_none(unsigned int code, const void *params, unsigned int size)
{
    return FALSE;
}

static inline BOOL vk_record_flat(unsigned int code, const void *params, unsigned int size)
{
    char *p = vk_record_begin(code, size);
    unsigned int i;

    if (!p) return FALSE;
    for (i = 0; i < size / 4; i++) ((volatile UINT32 *)p)[i] = ((const UINT32 *)params)[i];
    return TRUE;
}

static inline BOOL vk_record_push_constants(unsigned int code, const struct vkCmdPushConstants2_params *params, unsigned int size)
{
    const VkPushConstantsInfo *in = params->pPushConstantsInfo;
    const UINT32 *values;
    struct record
    {
        struct vkCmdPushConstants2_params params;
        VkPushConstantsInfo DECLSPEC_ALIGN(8) info;
        UINT32 DECLSPEC_ALIGN(8) values[1];
    } *p;
    unsigned int i;

    if (!in || in->pNext || in->size > 256 || (in->size & 3)) return FALSE;
    if (!(p = (struct record *)vk_record_begin(code, offsetof(struct record, values) + in->size))) return FALSE;
    p->params.commandBuffer = params->commandBuffer;
    p->params.pPushConstantsInfo = &p->info;
    p->info = *in;
    p->info.pValues = p->values;
    for (values = in->pValues, i = 0; i < in->size / 4; i++) ((volatile UINT32 *)p->values)[i] = values[i];
    return TRUE;
}

static inline BOOL vk_record_descriptor_offsets(unsigned int code, const struct vkCmdSetDescriptorBufferOffsets2EXT_params *params, unsigned int size)
{
    const VkSetDescriptorBufferOffsetsInfoEXT *in = params->pSetDescriptorBufferOffsetsInfo;
    struct record
    {
        struct vkCmdSetDescriptorBufferOffsets2EXT_params params;
        VkSetDescriptorBufferOffsetsInfoEXT DECLSPEC_ALIGN(8) info;
        VkDeviceSize DECLSPEC_ALIGN(8) offsets[1];
    } *p;
    UINT32 *indices;
    unsigned int i;

    if (!in || in->pNext || in->setCount > 16) return FALSE;
    if (!(p = (struct record *)vk_record_begin(code, offsetof(struct record, offsets) + in->setCount * 12))) return FALSE;
    indices = (UINT32 *)(p->offsets + in->setCount);
    p->params.commandBuffer = params->commandBuffer;
    p->params.pSetDescriptorBufferOffsetsInfo = &p->info;
    p->info = *in;
    p->info.pBufferIndices = indices;
    p->info.pOffsets = p->offsets;
    for (i = 0; i < in->setCount; i++)
    {
        ((volatile VkDeviceSize *)p->offsets)[i] = in->pOffsets[i];
        ((volatile UINT32 *)indices)[i] = in->pBufferIndices[i];
    }
    return TRUE;
}

static inline BOOL vk_record_vertex_buffers(unsigned int code, const struct vkCmdBindVertexBuffers2_params *in, unsigned int size)
{
    const unsigned int count = in->bindingCount;
    struct record
    {
        struct vkCmdBindVertexBuffers2_params params;
        UINT64 DECLSPEC_ALIGN(8) data[1];
    } *p;
    volatile UINT64 *data;
    unsigned int i;

    if (count > 32 || !in->pSizes || !in->pStrides) return FALSE;
    if (!(p = (struct record *)vk_record_begin(code, offsetof(struct record, data) + count * 32))) return FALSE;
    p->params = *in;
    data = p->data;
    p->params.pBuffers = (const VkBuffer *)data;
    p->params.pOffsets = (const VkDeviceSize *)(data + count);
    p->params.pSizes = (const VkDeviceSize *)(data + 2 * count);
    p->params.pStrides = (const VkDeviceSize *)(data + 3 * count);
    for (i = 0; i < count; i++)
    {
        data[i] = in->pBuffers[i];
        data[count + i] = in->pOffsets[i];
        data[2 * count + i] = in->pSizes[i];
        data[3 * count + i] = in->pStrides[i];
    }
    return TRUE;
}

C_ASSERT(sizeof(struct vkCmdPushConstants2_params) == sizeof(struct vkCmdPushConstants2KHR_params));
C_ASSERT(sizeof(struct vkCmdBindVertexBuffers2_params) == sizeof(struct vkCmdBindVertexBuffers2EXT_params));
C_ASSERT(sizeof(VkBuffer) == 8);

#include "loader_flat.h"
#define VK_FAST_vkCmdPushConstants2 ,vk_record_push_constants
#define VK_FAST_vkCmdPushConstants2KHR ,vk_record_push_constants
#define VK_FAST_vkCmdSetDescriptorBufferOffsets2EXT ,vk_record_descriptor_offsets
#define VK_FAST_vkCmdBindVertexBuffers2 ,vk_record_vertex_buffers

/* (vk_record_none for a call with no VK_FAST_ of its own) */
#define VK_FAST_PICK_(none, own, ...) own
#define VK_FAST_PICK(...) VK_FAST_PICK_(__VA_ARGS__, vk_record_none, )
#define UNIX_CALL(code, params) \
    (VK_FAST_PICK(VK_FAST_ ## code)(unix_ ## code, (const void *)(params), sizeof(*(params))) ? STATUS_SUCCESS \
                                                                                          : wine_vk_call(unix_ ## code, params))

VK_WORDS_END
#else
#define VK_WORDS_BEGIN
#define VK_WORDS_END
#define UNIX_CALL(code, params) WINE_UNIX_CALL(unix_ ## code, params)
#endif
/* (Proton: a Unix side exception ends the program, no assertion dialog) */
#define UNIX_CALL_CHECKED(code, params)                           \
    do {                                                          \
        NTSTATUS status = UNIX_CALL(code, params);                \
        if (status)                                               \
        {                                                         \
            ERR("Exception %#lx in Unix call.\n", status);        \
            ExitProcess(3);                                       \
        }                                                         \
    } while (0)

#endif /* __WINE_VULKAN_LOADER_H */
