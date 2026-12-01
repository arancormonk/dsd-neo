// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The vendored libusb's Linux usbfs backend (android/third_party/libusb/libusb/os/linux_usbfs.c, with
 * 0001-libusb-bound-the-synchronous-control-wait.patch) when a URB of one handle is reaped through another handle on the
 * same open file, as usbfs hands back any URB of the file to whichever descriptor reaps it. The backend is built with
 * its ioctl() calls routed to the scripted usbfs below, over a memfd that holds the device's descriptors, and two
 * contexts each wrap their own descriptor of that file.
 *
 * While the submitting handle is in service, a bulk transfer whose first URB fails is torn down as upstream does: the
 * rest of its URBs are discarded on that handle's own descriptor. Once the handle is retired, the same completion,
 * reaped through the other handle, must be dropped: no discard on the retired handle's descriptor (which may be closed
 * and its number reused), and no callback. A retired handle's descriptor wrapped by another context is outside the
 * retirement contract (libusb.h); this is the per-handle check that backs it up.
 *
 * A device that goes away (the descriptor polls POLLERR) has its transfers completed with NO_DEVICE, reaped first when
 * usbfs keeps them reapable after a disconnect. A callback in either step may retire the handle: the transfers left
 * must then stay as they are, neither reaped nor completed.
 */

#include "usbfs_test_ioctl.h"

#include <asm/ioctl.h> /* the _IO* macros the usbfs requests are made of */
#include <dsd-neo/core/safe_api.h>
#include <errno.h>
#include <libusb.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
#error "the vendored libusb.h declares libusb_retire_device_handle()"
#endif

/* linux_usbfs.c's MAX_BULK_BUFFER_LENGTH: what one URB carries when usbfs offers no bulk continuation. */
enum { kMaxUrbs = 16, kUrbLen = 16384, kTransferLen = 2 * kUrbLen };

static int g_failures;

static void
expect(const char* name, int ok, const char* what) {
    if (!ok) {
        g_failures++;
        DSD_FPRINTF(stderr, "FAIL %s: %s\n", name, what);
    }
}

/* ---- the scripted usbfs ---- */

struct urb_record {
    int fd;
    struct usbdevfs_urb* urb;
};

static struct urb_record g_submitted[kMaxUrbs];
static int g_submitted_count;
static struct urb_record g_reapable[kMaxUrbs]; /* completed URBs, each handed to the first reap on its descriptor */
static int g_reapable_count;
static struct urb_record g_discarded[kMaxUrbs];
static int g_discarded_count;
static uint32_t g_caps; /* what USBDEVFS_GET_CAPABILITIES reports for the next wrap */

int
dsd_test_usbfs_ioctl(int fd, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    void* arg = va_arg(args, void*);
    va_end(args);

    if (_IOC_TYPE(request) != 'U') { /* not a usbfs request */
        errno = ENOTTY;
        return -1;
    }
    switch (request) {
        case USBDEVFS_GET_CAPABILITIES:
            /* no bulk continuation or scatter-gather: a 32 KiB bulk transfer goes out as two URBs */
            *(uint32_t*)arg = g_caps;
            return 0;
        case USBDEVFS_CONNECTINFO: {
            struct usbdevfs_connectinfo* ci = arg;
            ci->devnum = 1;
            ci->slow = 0;
            return 0;
        }
        case USBDEVFS_GET_SPEED: return USB_SPEED_HIGH;
        case USBDEVFS_CLAIMINTERFACE:
        case USBDEVFS_RELEASEINTERFACE: return 0;
        case USBDEVFS_SUBMITURB:
            if (g_submitted_count >= kMaxUrbs) {
                errno = ENOMEM;
                return -1;
            }
            g_submitted[g_submitted_count].fd = fd;
            g_submitted[g_submitted_count].urb = arg;
            g_submitted_count++;
            return 0;
        case USBDEVFS_DISCARDURB:
            if (g_discarded_count < kMaxUrbs) {
                g_discarded[g_discarded_count].fd = fd;
                g_discarded[g_discarded_count].urb = arg;
                g_discarded_count++;
            }
            return 0;
        case USBDEVFS_REAPURBNDELAY:
            for (int i = 0; i < g_reapable_count; ++i) {
                if (g_reapable[i].fd != fd) {
                    continue;
                }
                *(void**)arg = g_reapable[i].urb;
                for (int j = i + 1; j < g_reapable_count; ++j) {
                    g_reapable[j - 1] = g_reapable[j];
                }
                g_reapable_count--;
                return 0;
            }
            errno = EAGAIN;
            return -1;
        default: errno = ENOTTY; return -1;
    }
}

/* The URB completes with this status, and the reap on this descriptor hands it back. */
static void
complete_urb(struct usbdevfs_urb* urb, int status, int reap_fd) {
    urb->status = status;
    urb->actual_length = 0;
    g_reapable[g_reapable_count].fd = reap_fd;
    g_reapable[g_reapable_count].urb = urb;
    g_reapable_count++;
}

/* ---- the device ---- */

/* An RTL2832U-like device: one configuration, one interface, one bulk IN endpoint. */
static const uint8_t kDescriptors[] = {
    /* device */
    18, LIBUSB_DT_DEVICE, 0x00, 0x02, 0x00, 0x00, 0x00, 64, 0xda, 0x0b, 0x38, 0x28, 0x00, 0x01, 1, 2, 3, 1,
    /* configuration, interface, bulk IN endpoint */
    9, LIBUSB_DT_CONFIG, 25, 0, 1, 1, 0, 0x80, 50, 9, LIBUSB_DT_INTERFACE, 0, 0, 1, 0xff, 0xff, 0xff, 0, 7,
    LIBUSB_DT_ENDPOINT, 0x81, LIBUSB_TRANSFER_TYPE_BULK, 0x00, 0x02, 0};

static int
descriptor_file(void) {
    const int fd = memfd_create("dsd-neo-usbfs-test", MFD_CLOEXEC);
    if (fd < 0 || write(fd, kDescriptors, sizeof(kDescriptors)) != (ssize_t)sizeof(kDescriptors)) {
        DSD_FPRINTF(stderr, "memfd: %d\n", errno);
        abort();
    }
    return fd;
}

/* ---- transfers ---- */

struct callback_record {
    int calls;
    enum libusb_transfer_status status;
};

static void LIBUSB_CALL
on_transfer(struct libusb_transfer* transfer) {
    struct callback_record* record = transfer->user_data;
    record->calls++;
    record->status = transfer->status;
}

/* Submits a 32 KiB bulk IN transfer on the handle; returns the index of its first URB in g_submitted. */
static int
submit_bulk(libusb_device_handle* handle, struct libusb_transfer* transfer, unsigned char* buffer,
            struct callback_record* record) {
    libusb_fill_bulk_transfer(transfer, handle, 0x81, buffer, kTransferLen, on_transfer, record, 0);
    const int first = g_submitted_count;
    if (libusb_submit_transfer(transfer) != 0 || g_submitted_count != first + 2) {
        DSD_FPRINTF(stderr, "bulk submission failed\n");
        abort();
    }
    return first;
}

static void
poll_context(libusb_context* ctx, int passes) {
    for (int i = 0; i < passes; ++i) {
        struct timeval tv = {0, 0};
        (void)libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
}

struct retiring_record {
    libusb_device_handle* handle;
    int calls;
};

/* The first transfer's callback retires its handle, as a reader that meets a wedge does. */
static void LIBUSB_CALL
retire_on_callback(struct libusb_transfer* transfer) {
    struct retiring_record* record = transfer->user_data;
    record->calls++;
    (void)libusb_retire_device_handle(record->handle);
}

/* Kept with the retired handle's context, for the life of the process. */
static libusb_context* g_kept_contexts[3];
static struct libusb_transfer* g_kept_transfer;
static unsigned char g_buffers[2][kTransferLen];

static void
reaped_through_another_handle(void) {
    const char* name = "reaped_through_another_handle";
    libusb_context* ctx_a = NULL;
    libusb_context* ctx_b = NULL;
    if (libusb_init(&ctx_a) != 0 || libusb_init(&ctx_b) != 0) {
        abort();
    }
    const int fd_a = descriptor_file();
    const int fd_b = dup(fd_a); /* the same open file, through a second descriptor */
    libusb_device_handle* handle_a = NULL;
    libusb_device_handle* handle_b = NULL;
    expect(name, libusb_wrap_sys_device(ctx_a, fd_a, &handle_a) == 0, "wrap the first descriptor");
    expect(name, libusb_wrap_sys_device(ctx_b, fd_b, &handle_b) == 0, "wrap the second descriptor");
    if (!handle_a || !handle_b) {
        return;
    }

    /* In service: the first URB stalls, reaped through the other handle, and the rest of the transfer is discarded on
     * the submitting handle's own descriptor; once that URB comes back the transfer completes. */
    struct libusb_transfer* healthy = libusb_alloc_transfer(0);
    struct callback_record healthy_record = {0, LIBUSB_TRANSFER_COMPLETED};
    int first = submit_bulk(handle_a, healthy, g_buffers[0], &healthy_record);
    complete_urb(g_submitted[first].urb, -EPIPE, fd_b);
    poll_context(ctx_b, 3);
    expect(name, g_discarded_count == 1, "the rest of the transfer was discarded");
    expect(name,
           g_discarded_count == 1 && g_discarded[0].fd == fd_a && g_discarded[0].urb == g_submitted[first + 1].urb,
           "on the submitting handle's descriptor");
    complete_urb(g_submitted[first + 1].urb, -ENOENT, fd_b);
    poll_context(ctx_b, 3);
    expect(name, healthy_record.calls == 1 && healthy_record.status == LIBUSB_TRANSFER_STALL,
           "the transfer completed with the stall");
    libusb_free_transfer(healthy);

    /* Retired with a transfer in flight: the same completion, reaped through the other handle, is dropped. */
    g_kept_transfer = libusb_alloc_transfer(0);
    struct callback_record retired_record = {0, LIBUSB_TRANSFER_COMPLETED};
    first = submit_bulk(handle_a, g_kept_transfer, g_buffers[1], &retired_record);
    expect(name, libusb_retire_device_handle(handle_a) == 0, "retire the first handle");
    const int discarded = g_discarded_count;
    complete_urb(g_submitted[first].urb, -EPIPE, fd_b);
    poll_context(ctx_b, 3);
    expect(name, g_reapable_count == 0, "the other handle reaped the completion");
    expect(name, g_discarded_count == discarded, "no discard on the retired handle's descriptor");
    expect(name, retired_record.calls == 0, "no callback for the retired handle's transfer");

    /* The other handle is still in service. */
    struct libusb_transfer* own = libusb_alloc_transfer(0);
    struct callback_record own_record = {0, LIBUSB_TRANSFER_COMPLETED};
    first = submit_bulk(handle_b, own, g_buffers[0], &own_record);
    complete_urb(g_submitted[first].urb, 0, fd_b);
    g_submitted[first].urb->actual_length = kUrbLen;
    complete_urb(g_submitted[first + 1].urb, 0, fd_b);
    g_submitted[first + 1].urb->actual_length = kUrbLen;
    poll_context(ctx_b, 3);
    expect(name, own_record.calls == 1 && own_record.status == LIBUSB_TRANSFER_COMPLETED,
           "the other handle's own transfer completes");
    libusb_free_transfer(own);

    libusb_close(handle_b);
    libusb_exit(ctx_b);
    libusb_close(handle_a); /* kept: a retired handle is never closed */
    libusb_exit(ctx_a);     /* kept too */
    g_kept_contexts[0] = ctx_a;
    (void)close(fd_b);
}

static struct libusb_transfer* g_disconnect_transfers[2][2];
static int g_kept_fds[2];
static unsigned char g_disconnect_buffers[2][2][512];

/* The device goes away with two transfers in flight, and the first one's callback retires the handle: the second must
 * be left as it is, whether usbfs hands the URBs back after the disconnect (reaped first) or not (completed NO_DEVICE). */
static void
disconnect_callback_retires(int reap_after_disconnect) {
    const char* name =
        reap_after_disconnect ? "disconnect_callback_retires (reaped after disconnect)" : "disconnect_callback_retires";
    libusb_context* ctx = NULL;
    if (libusb_init(&ctx) != 0) {
        abort();
    }
    g_caps = reap_after_disconnect ? USBDEVFS_CAP_REAP_AFTER_DISCONNECT : 0;
    const int fd = descriptor_file();
    libusb_device_handle* handle = NULL;
    expect(name, libusb_wrap_sys_device(ctx, fd, &handle) == 0, "wrap the descriptor");
    g_caps = 0;
    if (!handle) {
        return;
    }
    struct retiring_record retiring = {handle, 0};
    struct callback_record second = {0, LIBUSB_TRANSFER_COMPLETED};
    struct libusb_transfer** transfers = g_disconnect_transfers[reap_after_disconnect];
    const int first_urb = g_submitted_count;
    for (int i = 0; i < 2; ++i) {
        transfers[i] = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(transfers[i], handle, 0x81, g_disconnect_buffers[reap_after_disconnect][i], 512,
                                  i == 0 ? retire_on_callback : on_transfer, i == 0 ? (void*)&retiring : (void*)&second,
                                  0);
        expect(name, libusb_submit_transfer(transfers[i]) == 0, "a bulk transfer in flight");
    }
    expect(name, g_submitted_count == first_urb + 2, "one URB each");
    if (reap_after_disconnect) {
        complete_urb(g_submitted[first_urb].urb, -ENODEV, fd);
        complete_urb(g_submitted[first_urb + 1].urb, -ENODEV, fd);
    }

    /* The device goes away: the descriptor now polls POLLERR (a pipe with no reader). */
    int gone[2];
    if (pipe(gone) != 0) {
        abort();
    }
    (void)close(gone[0]);
    const int gone_fd = dup2(gone[1], fd);
    if (gone_fd < 0) {
        abort();
    }
    (void)close(gone[1]);
    g_kept_fds[reap_after_disconnect] = gone_fd; /* the retired handle's descriptor stays open */
    poll_context(ctx, 2);

    expect(name, retiring.calls == 1, "the first transfer was called back, and retired the handle");
    expect(name, libusb_device_handle_retired(handle) == 1, "the handle is retired");
    expect(name, second.calls == 0, "the second transfer was left as it is");
    if (reap_after_disconnect) {
        expect(name, g_reapable_count == 1, "its URB was not reaped");
        g_reapable_count = 0;
    }
    libusb_exit(ctx); /* kept: it holds a retired handle */
    g_kept_contexts[1 + reap_after_disconnect] = ctx;
}

int
main(void) {
    if (libusb_set_option(NULL, LIBUSB_OPTION_NO_DEVICE_DISCOVERY) != 0) {
        abort();
    }
    reaped_through_another_handle();
    disconnect_callback_retires(0);
    disconnect_callback_retires(1);

    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
