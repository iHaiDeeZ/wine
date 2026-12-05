/*
 * Copyright 2020 Nikolay Sivov for CodeWeavers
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

/* PS4 (WinePS4 v01.01): a minimal DirectComposition, enough for a program that shows one swapchain in its
 * window (GTA IV's D3D12 renderer: a target for its window, one visual, the swapchain as its content).
 * dxgi's CreateSwapChainForComposition makes that swapchain present to the program's window directly, so
 * the device, target and visual only need to exist and say yes; nothing is composed. */

#define COBJMACROS
#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "objidl.h"
#include "dxgi.h"
#include "initguid.h"
#include "dcomp.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dcomp);

struct composition_target
{
    IDCompositionTarget IDCompositionTarget_iface;
    LONG refcount;
    IDCompositionVisual *root;
};

struct composition_visual
{
    IDCompositionVisual IDCompositionVisual_iface;
    LONG refcount;
    IUnknown *content;
};

struct composition_device
{
    IDCompositionDevice IDCompositionDevice_iface;
    LONG refcount;
};

/* the target */

static inline struct composition_target *impl_from_IDCompositionTarget(IDCompositionTarget *iface)
{
    return CONTAINING_RECORD(iface, struct composition_target, IDCompositionTarget_iface);
}

static HRESULT STDMETHODCALLTYPE target_QueryInterface(IDCompositionTarget *iface, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IDCompositionTarget) || IsEqualIID(iid, &IID_IUnknown))
    {
        IDCompositionTarget_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    WARN("%s not available.\n", debugstr_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE target_AddRef(IDCompositionTarget *iface)
{
    return InterlockedIncrement(&impl_from_IDCompositionTarget(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE target_Release(IDCompositionTarget *iface)
{
    struct composition_target *target = impl_from_IDCompositionTarget(iface);
    ULONG refcount = InterlockedDecrement(&target->refcount);

    if (!refcount)
    {
        if (target->root) IDCompositionVisual_Release(target->root);
        free(target);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE target_SetRoot(IDCompositionTarget *iface, IDCompositionVisual *visual)
{
    struct composition_target *target = impl_from_IDCompositionTarget(iface);

    TRACE("%p, %p.\n", iface, visual);
    if (visual) IDCompositionVisual_AddRef(visual);
    if (target->root) IDCompositionVisual_Release(target->root);
    target->root = visual;
    return S_OK;
}

static const IDCompositionTargetVtbl target_vtbl =
{
    target_QueryInterface,
    target_AddRef,
    target_Release,
    target_SetRoot,
};

/* the visual: its content is kept; everything else is accepted and ignored */

static inline struct composition_visual *impl_from_IDCompositionVisual(IDCompositionVisual *iface)
{
    return CONTAINING_RECORD(iface, struct composition_visual, IDCompositionVisual_iface);
}

static HRESULT STDMETHODCALLTYPE visual_QueryInterface(IDCompositionVisual *iface, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IDCompositionVisual) || IsEqualIID(iid, &IID_IUnknown))
    {
        IDCompositionVisual_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    WARN("%s not available.\n", debugstr_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE visual_AddRef(IDCompositionVisual *iface)
{
    return InterlockedIncrement(&impl_from_IDCompositionVisual(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE visual_Release(IDCompositionVisual *iface)
{
    struct composition_visual *visual = impl_from_IDCompositionVisual(iface);
    ULONG refcount = InterlockedDecrement(&visual->refcount);

    if (!refcount)
    {
        if (visual->content) IUnknown_Release(visual->content);
        free(visual);
    }
    return refcount;
}

static HRESULT STDMETHODCALLTYPE visual_SetOffsetXAnimation(IDCompositionVisual *iface, IDCompositionAnimation *a) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetOffsetX(IDCompositionVisual *iface, float x) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetOffsetYAnimation(IDCompositionVisual *iface, IDCompositionAnimation *a) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetOffsetY(IDCompositionVisual *iface, float y) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetTransformObject(IDCompositionVisual *iface, IDCompositionTransform *t) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetTransform(IDCompositionVisual *iface, const D2D_MATRIX_3X2_F *m) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetTransformParent(IDCompositionVisual *iface, IDCompositionVisual *v) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetEffect(IDCompositionVisual *iface, IDCompositionEffect *e) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetBitmapInterpolationMode(IDCompositionVisual *iface,
        enum DCOMPOSITION_BITMAP_INTERPOLATION_MODE mode) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetBorderMode(IDCompositionVisual *iface, enum DCOMPOSITION_BORDER_MODE mode) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetClipObject(IDCompositionVisual *iface, IDCompositionClip *c) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetClip(IDCompositionVisual *iface, const D2D_RECT_F *r) { return S_OK; }

static HRESULT STDMETHODCALLTYPE visual_SetContent(IDCompositionVisual *iface, IUnknown *content)
{
    struct composition_visual *visual = impl_from_IDCompositionVisual(iface);

    TRACE("%p, %p.\n", iface, content);
    if (content) IUnknown_AddRef(content);
    if (visual->content) IUnknown_Release(visual->content);
    visual->content = content;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE visual_AddVisual(IDCompositionVisual *iface, IDCompositionVisual *v, BOOL above,
        IDCompositionVisual *reference) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_RemoveVisual(IDCompositionVisual *iface, IDCompositionVisual *v) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_RemoveAllVisuals(IDCompositionVisual *iface) { return S_OK; }
static HRESULT STDMETHODCALLTYPE visual_SetCompositeMode(IDCompositionVisual *iface, enum DCOMPOSITION_COMPOSITE_MODE mode) { return S_OK; }

static const IDCompositionVisualVtbl visual_vtbl =
{
    visual_QueryInterface,
    visual_AddRef,
    visual_Release,
    visual_SetOffsetXAnimation,
    visual_SetOffsetX,
    visual_SetOffsetYAnimation,
    visual_SetOffsetY,
    visual_SetTransformObject,
    visual_SetTransform,
    visual_SetTransformParent,
    visual_SetEffect,
    visual_SetBitmapInterpolationMode,
    visual_SetBorderMode,
    visual_SetClipObject,
    visual_SetClip,
    visual_SetContent,
    visual_AddVisual,
    visual_RemoveVisual,
    visual_RemoveAllVisuals,
    visual_SetCompositeMode,
};

/* the device */

static inline struct composition_device *impl_from_IDCompositionDevice(IDCompositionDevice *iface)
{
    return CONTAINING_RECORD(iface, struct composition_device, IDCompositionDevice_iface);
}

static HRESULT STDMETHODCALLTYPE device_QueryInterface(IDCompositionDevice *iface, REFIID iid, void **out)
{
    if (IsEqualIID(iid, &IID_IDCompositionDevice) || IsEqualIID(iid, &IID_IUnknown))
    {
        IDCompositionDevice_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    WARN("%s not available.\n", debugstr_guid(iid));
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE device_AddRef(IDCompositionDevice *iface)
{
    return InterlockedIncrement(&impl_from_IDCompositionDevice(iface)->refcount);
}

static ULONG STDMETHODCALLTYPE device_Release(IDCompositionDevice *iface)
{
    struct composition_device *device = impl_from_IDCompositionDevice(iface);
    ULONG refcount = InterlockedDecrement(&device->refcount);

    if (!refcount) free(device);
    return refcount;
}

static HRESULT STDMETHODCALLTYPE device_Commit(IDCompositionDevice *iface) { return S_OK; }
static HRESULT STDMETHODCALLTYPE device_WaitForCommitCompletion(IDCompositionDevice *iface) { return S_OK; }

static HRESULT STDMETHODCALLTYPE device_GetFrameStatistics(IDCompositionDevice *iface,
        DCOMPOSITION_FRAME_STATISTICS *statistics)
{
    LARGE_INTEGER now, frequency;

    if (!statistics) return E_INVALIDARG;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    memset(statistics, 0, sizeof(*statistics));
    statistics->lastFrameTime = now;
    statistics->currentCompositionRate.Numerator = 60;
    statistics->currentCompositionRate.Denominator = 1;
    statistics->currentTime = now;
    statistics->timeFrequency = frequency;
    statistics->nextEstimatedFrameTime.QuadPart = now.QuadPart + frequency.QuadPart / 60;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE device_CreateTargetForHwnd(IDCompositionDevice *iface, HWND hwnd, BOOL topmost,
        IDCompositionTarget **out)
{
    struct composition_target *target;

    TRACE("%p, %p, %d, %p.\n", iface, hwnd, topmost, out);
    if (!out) return E_INVALIDARG;
    if (!(target = calloc(1, sizeof(*target)))) return E_OUTOFMEMORY;
    target->IDCompositionTarget_iface.lpVtbl = &target_vtbl;
    target->refcount = 1;
    *out = &target->IDCompositionTarget_iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE device_CreateVisual(IDCompositionDevice *iface, IDCompositionVisual **out)
{
    struct composition_visual *visual;

    TRACE("%p, %p.\n", iface, out);
    if (!out) return E_INVALIDARG;
    if (!(visual = calloc(1, sizeof(*visual)))) return E_OUTOFMEMORY;
    visual->IDCompositionVisual_iface.lpVtbl = &visual_vtbl;
    visual->refcount = 1;
    *out = &visual->IDCompositionVisual_iface;
    return S_OK;
}

#define NOT_DONE(name) FIXME("%p: %s isn't there (WinePS4's dcomp has a target, visuals and swapchain content).\n", iface, name)

static HRESULT STDMETHODCALLTYPE device_CreateSurface(IDCompositionDevice *iface, UINT width, UINT height,
        DXGI_FORMAT format, DXGI_ALPHA_MODE alpha, IDCompositionSurface **out)
{ NOT_DONE("CreateSurface"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateVirtualSurface(IDCompositionDevice *iface, UINT width, UINT height,
        DXGI_FORMAT format, DXGI_ALPHA_MODE alpha, IDCompositionVirtualSurface **out)
{ NOT_DONE("CreateVirtualSurface"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateSurfaceFromHandle(IDCompositionDevice *iface, HANDLE handle, IUnknown **out)
{ NOT_DONE("CreateSurfaceFromHandle"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateSurfaceFromHwnd(IDCompositionDevice *iface, HWND hwnd, IUnknown **out)
{ NOT_DONE("CreateSurfaceFromHwnd"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateTranslateTransform(IDCompositionDevice *iface, IDCompositionTranslateTransform **out)
{ NOT_DONE("CreateTranslateTransform"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateScaleTransform(IDCompositionDevice *iface, IDCompositionScaleTransform **out)
{ NOT_DONE("CreateScaleTransform"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateRotateTransform(IDCompositionDevice *iface, IDCompositionRotateTransform **out)
{ NOT_DONE("CreateRotateTransform"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateSkewTransform(IDCompositionDevice *iface, IDCompositionSkewTransform **out)
{ NOT_DONE("CreateSkewTransform"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateMatrixTransform(IDCompositionDevice *iface, IDCompositionMatrixTransform **out)
{ NOT_DONE("CreateMatrixTransform"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateTransformGroup(IDCompositionDevice *iface, IDCompositionTransform **transforms,
        UINT count, IDCompositionTransform **out)
{ NOT_DONE("CreateTransformGroup"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateTranslateTransform3D(IDCompositionDevice *iface, IDCompositionTranslateTransform3D **out)
{ NOT_DONE("CreateTranslateTransform3D"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateScaleTransform3D(IDCompositionDevice *iface, IDCompositionScaleTransform3D **out)
{ NOT_DONE("CreateScaleTransform3D"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateRotateTransform3D(IDCompositionDevice *iface, IDCompositionRotateTransform3D **out)
{ NOT_DONE("CreateRotateTransform3D"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateMatrixTransform3D(IDCompositionDevice *iface, IDCompositionMatrixTransform3D **out)
{ NOT_DONE("CreateMatrixTransform3D"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateTransform3DGroup(IDCompositionDevice *iface, IDCompositionTransform3D **transforms,
        UINT count, IDCompositionTransform3D **out)
{ NOT_DONE("CreateTransform3DGroup"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateEffectGroup(IDCompositionDevice *iface, IDCompositionEffectGroup **out)
{ NOT_DONE("CreateEffectGroup"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateRectangleClip(IDCompositionDevice *iface, IDCompositionRectangleClip **out)
{ NOT_DONE("CreateRectangleClip"); *out = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE device_CreateAnimation(IDCompositionDevice *iface, IDCompositionAnimation **out)
{ NOT_DONE("CreateAnimation"); *out = NULL; return E_NOTIMPL; }

static HRESULT STDMETHODCALLTYPE device_CheckDeviceState(IDCompositionDevice *iface, BOOL *valid)
{
    if (!valid) return E_INVALIDARG;
    *valid = TRUE;
    return S_OK;
}

static const IDCompositionDeviceVtbl device_vtbl =
{
    device_QueryInterface,
    device_AddRef,
    device_Release,
    device_Commit,
    device_WaitForCommitCompletion,
    device_GetFrameStatistics,
    device_CreateTargetForHwnd,
    device_CreateVisual,
    device_CreateSurface,
    device_CreateVirtualSurface,
    device_CreateSurfaceFromHandle,
    device_CreateSurfaceFromHwnd,
    device_CreateTranslateTransform,
    device_CreateScaleTransform,
    device_CreateRotateTransform,
    device_CreateSkewTransform,
    device_CreateMatrixTransform,
    device_CreateTransformGroup,
    device_CreateTranslateTransform3D,
    device_CreateScaleTransform3D,
    device_CreateRotateTransform3D,
    device_CreateMatrixTransform3D,
    device_CreateTransform3DGroup,
    device_CreateEffectGroup,
    device_CreateRectangleClip,
    device_CreateAnimation,
    device_CheckDeviceState,
};

HRESULT WINAPI DCompositionCreateDevice(IDXGIDevice *dxgi_device, REFIID iid, void **out)
{
    struct composition_device *device;
    HRESULT hr;

    TRACE("%p, %s, %p.\n", dxgi_device, debugstr_guid(iid), out);
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!(device = calloc(1, sizeof(*device)))) return E_OUTOFMEMORY;
    device->IDCompositionDevice_iface.lpVtbl = &device_vtbl;
    device->refcount = 1;
    hr = IDCompositionDevice_QueryInterface(&device->IDCompositionDevice_iface, iid, out);
    IDCompositionDevice_Release(&device->IDCompositionDevice_iface);
    return hr;
}

HRESULT WINAPI DCompositionCreateDevice2(IUnknown *rendering_device, REFIID iid, void **device)
{
    FIXME("%p, %s, %p.\n", rendering_device, debugstr_guid(iid), device);

    return E_NOTIMPL;
}

HRESULT WINAPI DCompositionCreateDevice3(IUnknown *rendering_device, REFIID iid, void **device)
{
    FIXME("%p, %s, %p.\n", rendering_device, debugstr_guid(iid), device);

    return E_NOTIMPL;
}
