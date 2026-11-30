/*
 * WinePS4: the PS4's controllers as Xbox 360 controllers (HID gamepads)
 *
 * The WinePS4 desktop reads the controllers (scePad) and sends each one's state over a Unix socket
 * (ps4_pad.h); this bus shows them to Windows as XInput-compatible HID gamepads, built as the SDL
 * bus builds a game controller's (hid_device_add_gamepad), so xinput, dinput, Windows.Gaming.Input
 * and raw HID see them. Rumble goes back to the desktop. It takes the SDL bus's place in the unix
 * call table (unixlib.c): the PE side starts it as it would SDL's.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#ifdef __PS4_WINE__

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ddk/hidtypes.h"
#include "hidusage.h"

#include "wine/debug.h"
#include "wine/unixlib.h"

#include "unix_private.h"
#include "ps4_pad.h"

WINE_DEFAULT_DEBUG_CHANNEL(hid);

struct ps4_pad
{
    struct unix_device unix_device;
    UINT index;
    BOOL started;
};

static inline struct ps4_pad *impl_from_unix_device( struct unix_device *iface )
{
    return CONTAINING_RECORD( iface, struct ps4_pad, unix_device );
}

static struct list event_queue = LIST_INIT( event_queue );
static pthread_mutex_t pad_cs = PTHREAD_MUTEX_INITIALIZER;  /* pads[], the socket's writes */
static struct ps4_pad *pads[PS4_PAD_COUNT];
static int pad_fd = -1;
static volatile LONG quitting;
static char received[sizeof(struct ps4_pad_message)];
static size_t received_size;

static BOOL send_message( const struct ps4_pad_message *msg )
{
    const char *ptr = (const char *)msg;
    size_t size = sizeof(*msg);

    while (size)
    {
        ssize_t ret = write( pad_fd, ptr, size );  /* (Wine ignores SIGPIPE) */
        if (ret < 0 && errno == EINTR) continue;
        if (ret <= 0) return FALSE;
        ptr += ret;
        size -= ret;
    }
    return TRUE;
}

static void ps4_pad_destroy( struct unix_device *iface )
{
}

static NTSTATUS ps4_pad_start( struct unix_device *iface )
{
    struct ps4_pad *impl = impl_from_unix_device( iface );

    pthread_mutex_lock( &pad_cs );
    impl->started = TRUE;
    pthread_mutex_unlock( &pad_cs );
    return STATUS_SUCCESS;
}

static void ps4_pad_stop( struct unix_device *iface )
{
    struct ps4_pad *impl = impl_from_unix_device( iface );

    pthread_mutex_lock( &pad_cs );
    impl->started = FALSE;
    if (impl->index < PS4_PAD_COUNT && pads[impl->index] == impl) pads[impl->index] = NULL;
    pthread_mutex_unlock( &pad_cs );
}

static NTSTATUS send_rumble( struct ps4_pad *impl, USHORT large, USHORT small, UINT duration_ms )
{
    struct ps4_pad_message msg = { .type = PS4_PAD_RUMBLE, .index = impl->index,
                                   .large = large, .small = small, .duration_ms = duration_ms };

    pthread_mutex_lock( &pad_cs );
    if (pad_fd != -1) send_message( &msg );
    pthread_mutex_unlock( &pad_cs );
    return STATUS_SUCCESS;
}

static NTSTATUS ps4_pad_haptics_start( struct unix_device *iface, UINT duration_ms,
                                       USHORT rumble_intensity, USHORT buzz_intensity,
                                       USHORT left_intensity, USHORT right_intensity )
{
    TRACE( "iface %p, duration_ms %u, rumble %u, buzz %u\n", iface, duration_ms, rumble_intensity, buzz_intensity );
    return send_rumble( impl_from_unix_device( iface ), rumble_intensity, buzz_intensity,
                        duration_ms == 0xffff ? 0 : duration_ms );
}

static NTSTATUS ps4_pad_haptics_stop( struct unix_device *iface )
{
    return send_rumble( impl_from_unix_device( iface ), 0, 0, 0 );
}

static NTSTATUS ps4_pad_physical_device_control( struct unix_device *iface, USAGE control )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS ps4_pad_physical_device_set_gain( struct unix_device *iface, BYTE percent )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS ps4_pad_physical_effect_control( struct unix_device *iface, BYTE index, USAGE control, BYTE iterations )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS ps4_pad_physical_effect_update( struct unix_device *iface, BYTE index, struct effect_params *params )
{
    return STATUS_NOT_SUPPORTED;
}

static const struct hid_device_vtbl ps4_pad_vtbl =
{
    ps4_pad_destroy,
    ps4_pad_start,
    ps4_pad_stop,
    ps4_pad_haptics_start,
    ps4_pad_haptics_stop,
    ps4_pad_physical_device_control,
    ps4_pad_physical_device_set_gain,
    ps4_pad_physical_effect_control,
    ps4_pad_physical_effect_update,
};

/* the controller's buttons as the SDL bus numbers a game controller's (xinput reads buttons 1-10,
 * the hat for the D-pad, any vendor button as Guide) */
static void set_state( struct unix_device *iface, const struct ps4_pad_message *msg )
{
    static const struct { USHORT bit; ULONG button; } buttons[] =
    {
        { PS4_PAD_A, 0 }, { PS4_PAD_B, 1 }, { PS4_PAD_X, 2 }, { PS4_PAD_Y, 3 },
        { PS4_PAD_LEFT_SHOULDER, 4 }, { PS4_PAD_RIGHT_SHOULDER, 5 }, { PS4_PAD_BACK, 6 }, { PS4_PAD_START, 7 },
        { PS4_PAD_LEFT_THUMB, 8 }, { PS4_PAD_RIGHT_THUMB, 9 }, { PS4_PAD_DPAD_UP, 10 }, { PS4_PAD_DPAD_RIGHT, 11 },
        { PS4_PAD_DPAD_DOWN, 12 }, { PS4_PAD_DPAD_LEFT, 13 }, { PS4_PAD_GUIDE, 16 },
    };
    LONG hat_x = 0, hat_y = 0;
    UINT i;

    hid_device_set_abs_axis( iface, 0, msg->lx );
    hid_device_set_abs_axis( iface, 1, msg->ly );
    hid_device_set_abs_axis( iface, 2, msg->rx );
    hid_device_set_abs_axis( iface, 3, msg->ry );
    hid_device_set_abs_axis( iface, 4, msg->left_trigger * 32767 / 255 );
    hid_device_set_abs_axis( iface, 5, msg->right_trigger * 32767 / 255 );
    for (i = 0; i < ARRAY_SIZE(buttons); i++)
        hid_device_set_button( iface, buttons[i].button, (msg->buttons & buttons[i].bit) != 0 );
    if (msg->buttons & PS4_PAD_DPAD_LEFT) hat_x = -1;
    if (msg->buttons & PS4_PAD_DPAD_RIGHT) hat_x = +1;
    if (msg->buttons & PS4_PAD_DPAD_UP) hat_y = -1;
    if (msg->buttons & PS4_PAD_DPAD_DOWN) hat_y = +1;
    hid_device_set_hatswitch_x( iface, 0, hat_x );
    hid_device_set_hatswitch_y( iface, 0, hat_y );
}

/* (bus thread) a controller connected: an Xbox 360 controller to Windows */
static void add_pad( const struct ps4_pad_message *msg )
{
    const USAGE_AND_PAGE device_usage = { .UsagePage = HID_USAGE_PAGE_GENERIC, .Usage = HID_USAGE_GENERIC_GAMEPAD };
    struct device_desc desc =
    {
        .vid = 0x045e,  /* Xbox 360 Controller: is_xbox_gamepad, games' own button prompts */
        .pid = 0x028e,
        .version = 0x0114,
        .input = -1,
        .uid = msg->index,
        .bus_type = BUS_TYPE_USB,
        .is_gamepad = TRUE,
    };
    struct ps4_pad *impl;
    static const char product[] = "Controller (XBOX 360 For Windows)";
    char serial[16];

    ntdll_umbstowcs( "Microsoft", sizeof("Microsoft"), desc.manufacturer, ARRAY_SIZE(desc.manufacturer) );
    ntdll_umbstowcs( product, sizeof(product), desc.product, ARRAY_SIZE(desc.product) );
    snprintf( serial, sizeof(serial), "PS4%u", msg->index );
    ntdll_umbstowcs( serial, strlen( serial ) + 1, desc.serialnumber, ARRAY_SIZE(desc.serialnumber) );

    if (!(impl = hid_device_create( &ps4_pad_vtbl, sizeof(struct ps4_pad) ))) return;
    impl->index = msg->index;
    if (!hid_device_begin_report_descriptor( &impl->unix_device, &device_usage ) ||
        !hid_device_add_gamepad( &impl->unix_device ) ||
        !hid_device_add_haptics( &impl->unix_device ) ||
        !hid_device_end_report_descriptor( &impl->unix_device ))
    {
        ERR( "controller %u: no report descriptor\n", msg->index );
        impl->unix_device.vtbl->destroy( &impl->unix_device );
        return;
    }
    set_state( &impl->unix_device, msg );
    pthread_mutex_lock( &pad_cs );
    pads[msg->index] = impl;
    pthread_mutex_unlock( &pad_cs );
    TRACE( "controller %u: %s\n", msg->index, debugstr_device_desc( &desc ) );
    bus_event_queue_device_created( &event_queue, &impl->unix_device, &desc );
}

static void remove_pad( UINT index )
{
    struct ps4_pad *impl;

    pthread_mutex_lock( &pad_cs );
    impl = pads[index];
    pads[index] = NULL;
    pthread_mutex_unlock( &pad_cs );
    if (impl) bus_event_queue_device_removed( &event_queue, &impl->unix_device );
}

/* (bus thread) */
static void handle_message( const struct ps4_pad_message *msg )
{
    struct ps4_pad *impl;
    BOOL started;

    if (msg->type != PS4_PAD_STATE || msg->index >= PS4_PAD_COUNT) return;
    pthread_mutex_lock( &pad_cs );
    impl = pads[msg->index];
    started = impl && impl->started;
    pthread_mutex_unlock( &pad_cs );

    if (!msg->value)
    {
        remove_pad( msg->index );
        return;
    }
    if (!impl)
    {
        add_pad( msg );
        return;
    }
    if (!started) return;  /* (not yet: the PE side starts it) */
    set_state( &impl->unix_device, msg );
    if (hid_device_sync_report( &impl->unix_device ))
        bus_event_queue_input_report( &event_queue, &impl->unix_device, impl->unix_device.hid_device_state.report_buf,
                                      impl->unix_device.hid_device_state.report_len );
}

static void lost_desktop(void)
{
    UINT i;

    pthread_mutex_lock( &pad_cs );
    if (pad_fd != -1) close( pad_fd );
    pad_fd = -1;
    received_size = 0;
    pthread_mutex_unlock( &pad_cs );
    for (i = 0; i < PS4_PAD_COUNT; i++) remove_pad( i );
}

/* (bus thread) the desktop's socket; tried again every second while it isn't there */
static void connect_desktop(void)
{
    static time_t last_try;
    struct sockaddr_un addr;
    struct ps4_pad_message hello = { .type = PS4_PAD_HELLO };
    time_t now = time( NULL );
    int fd;

    if (pad_fd != -1 || now == last_try) return;
    last_try = now;
    if ((fd = socket( AF_UNIX, SOCK_STREAM, 0 )) == -1) return;
    memset( &addr, 0, sizeof(addr) );
    addr.sun_family = AF_UNIX;
    strcpy( addr.sun_path, PS4_PAD_SOCKET );
#ifdef HAVE_STRUCT_SOCKADDR_UN_SUN_LEN
    addr.sun_len = sizeof(addr);
#endif
    if (connect( fd, (struct sockaddr *)&addr, sizeof(addr) ) == -1)
    {
        close( fd );
        return;
    }
    pthread_mutex_lock( &pad_cs );
    pad_fd = fd;
    hello.value = getpid();
    if (!send_message( &hello ))
    {
        close( fd );
        pad_fd = -1;
    }
    pthread_mutex_unlock( &pad_cs );
    if (pad_fd != -1) TRACE( "connected to the desktop's controllers\n" );
}

NTSTATUS ps4_bus_init( void *args )
{
    TRACE( "args %p\n", args );
    quitting = 0;
    connect_desktop();
    return STATUS_SUCCESS;
}

NTSTATUS ps4_bus_wait( void *args )
{
    struct bus_event *result = args;

    /* cleanup previously returned event */
    bus_event_cleanup( result );

    while (!quitting)
    {
        struct pollfd pfd;
        ssize_t got;

        if (bus_event_queue_pop( &event_queue, result )) return STATUS_PENDING;
        connect_desktop();
        if (pad_fd == -1)
        {
            const struct timespec wait = { 0, 250000000 };
            nanosleep( &wait, NULL );
            continue;
        }
        pfd.fd = pad_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll( &pfd, 1, 100 ) <= 0) continue;
        got = recv( pad_fd, received + received_size, sizeof(received) - received_size, 0 );
        if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (got <= 0)
        {
            WARN( "lost the desktop's controllers\n" );
            lost_desktop();
            continue;
        }
        received_size += got;
        if (received_size == sizeof(received))
        {
            struct ps4_pad_message msg;
            memcpy( &msg, received, sizeof(msg) );
            received_size = 0;
            handle_message( &msg );
        }
    }

    TRACE( "PS4 bus exiting\n" );
    pthread_mutex_lock( &pad_cs );
    if (pad_fd != -1) close( pad_fd );
    pad_fd = -1;
    pthread_mutex_unlock( &pad_cs );
    bus_event_queue_destroy( &event_queue );
    return STATUS_SUCCESS;
}

NTSTATUS ps4_bus_stop( void *args )
{
    quitting = 1;
    return STATUS_SUCCESS;
}

#endif /* __PS4_WINE__ */
