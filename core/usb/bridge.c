/*
 * USB bridge backend: forwards every USB event to an external peer process
 * over a TCP connection and applies the peer's reply.
 *
 * Usage: usb_plug_device(2, { "bridge", "HOST:PORT" }, ...)
 *
 * The exchange is strictly synchronous: the emulator blocks until the peer
 * answers each event, so a run is deterministic in emulated time no matter
 * how slow the peer is. The wire format is documented in bridge.md.
 */

#include "device.h"
#include "usb.h"

#include "../defines.h"
#include "../emu.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

int usb_bridge_device(usb_event_t *event) {
    event->type = USB_NO_EVENT;
    return ENOSYS;
}

#else

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define BRIDGE_VERSION 1
#define BRIDGE_HEADER_SIZE 20
#define BRIDGE_MAX_PAYLOAD 0x5000

enum {
    BRIDGE_FLAG_HOST         = 1 << 0,
    BRIDGE_FLAG_DEFERRED     = 1 << 1,
    BRIDGE_FLAG_SUPPORTS_HNP = 1 << 2,
    BRIDGE_FLAG_PENDING      = 1 << 3,
    BRIDGE_FLAG_HAS_BUFFER   = 1 << 4,
};

typedef struct bridge_context {
    int fd;
    uint8_t frame[BRIDGE_HEADER_SIZE + BRIDGE_MAX_PAYLOAD];
    uint8_t buffer[BRIDGE_MAX_PAYLOAD];
} bridge_context_t;

static void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

static uint32_t get16(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t get32(const uint8_t *p) {
    return get16(p) | get16(p + 2) << 16;
}

static bool write_all(int fd, const uint8_t *data, size_t size) {
    while (size) {
        ssize_t n = send(fd, data, size, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        data += n;
        size -= (size_t)n;
    }
    return true;
}

static bool read_all(int fd, uint8_t *data, size_t size) {
    while (size) {
        ssize_t n = recv(fd, data, size, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        data += n;
        size -= (size_t)n;
    }
    return true;
}

static int bridge_connect(const char *target) {
    char host[256];
    const char *colon = strrchr(target, ':');
    struct addrinfo hints, *res, *ai;
    int fd = -1;
    size_t host_len;

    if (!colon || colon == target || !colon[1]) {
        return -1;
    }
    host_len = (size_t)(colon - target);
    if (host_len >= sizeof(host)) {
        return -1;
    }
    memcpy(host, target, host_len);
    host[host_len] = '\0';

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, colon + 1, &hints, &res)) {
        return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (!connect(fd, ai->ai_addr, ai->ai_addrlen)) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* Encode the event (as received from the emulator) into context->frame. */
static size_t bridge_encode(bridge_context_t *context, const usb_event_t *event) {
    uint8_t *h = context->frame;
    const uint8_t *payload = NULL;
    uint32_t payload_len = 0;
    uint8_t flags = 0;
    uint8_t init_args[BRIDGE_MAX_PAYLOAD];

    memset(h, 0, BRIDGE_HEADER_SIZE);
    /* When the peer was asked, as the controller's frame index sees it. */
    put16(h + 14, (uint16_t)(usb.regs.hcor.frindex & 0x3FFF));
    flags |= event->host ? BRIDGE_FLAG_HOST : 0;
    flags |= event->deferred ? BRIDGE_FLAG_DEFERRED : 0;
    flags |= event->supports_hnp ? BRIDGE_FLAG_SUPPORTS_HNP : 0;
    flags |= event->pending ? BRIDGE_FLAG_PENDING : 0;

    switch (event->type) {
        case USB_INIT_EVENT: {
            /* Payload: the arguments after "bridge HOST:PORT", NUL separated. */
            int i;
            for (i = 2; i < event->info.init.argc; i++) {
                size_t len = strlen(event->info.init.argv[i]) + 1;
                if (payload_len + len > sizeof(init_args)) {
                    break;
                }
                memcpy(init_args + payload_len, event->info.init.argv[i], len);
                payload_len += (uint32_t)len;
            }
            payload = init_args;
            put32(h + 16, (uint32_t)(event->info.init.argc > 2 ? event->info.init.argc - 2 : 0));
            break;
        }
        case USB_TRANSFER_REQUEST_EVENT:
        case USB_TRANSFER_RESPONSE_EVENT: {
            const usb_transfer_info_t *t = &event->info.transfer;
            put16(h + 4, t->length);
            put16(h + 6, t->max_pkt_size);
            h[8] = (uint8_t)t->status;
            h[9] = t->address;
            h[10] = t->endpoint;
            h[11] = t->type;
            h[12] = t->direction;
            if (t->buffer) {
                flags |= BRIDGE_FLAG_HAS_BUFFER;
                payload = t->buffer;
                payload_len = t->length;
            }
            break;
        }
        case USB_TIMER_EVENT:
            h[13] = (uint8_t)event->info.timer.mode;
            put32(h + 16, event->info.timer.useconds);
            break;
        default:
            break;
    }
    if (payload_len > BRIDGE_MAX_PAYLOAD) {
        payload_len = BRIDGE_MAX_PAYLOAD;
    }
    h[0] = (uint8_t)event->type;
    h[1] = flags;
    h[2] = event->speed;
    h[3] = BRIDGE_VERSION;
    put16(h + 14, 0);
    if (payload_len) {
        memmove(context->frame + BRIDGE_HEADER_SIZE, payload, payload_len);
    }
    return BRIDGE_HEADER_SIZE + payload_len;
}

/* Send one event, wait for the reply and apply it to *event. */
static int bridge_exchange(bridge_context_t *context, usb_event_t *event) {
    uint8_t len_buf[4];
    size_t size = bridge_encode(context, event);
    uint32_t reply_size, payload_len;
    uint8_t *h = context->frame;
    uint8_t flags;

    put32(len_buf, (uint32_t)size);
    if (!write_all(context->fd, len_buf, 4) ||
        !write_all(context->fd, context->frame, size) ||
        !read_all(context->fd, len_buf, 4)) {
        return EPIPE;
    }
    reply_size = get32(len_buf);
    if (reply_size < BRIDGE_HEADER_SIZE ||
        reply_size > BRIDGE_HEADER_SIZE + BRIDGE_MAX_PAYLOAD ||
        !read_all(context->fd, context->frame, reply_size)) {
        return EPROTO;
    }
    if (h[3] != BRIDGE_VERSION) {
        return EPROTO;
    }
    payload_len = reply_size - BRIDGE_HEADER_SIZE;
    flags = h[1];

    event->type = (usb_event_type_t)h[0];
    event->host = !!(flags & BRIDGE_FLAG_HOST);
    event->deferred = !!(flags & BRIDGE_FLAG_DEFERRED);
    event->supports_hnp = !!(flags & BRIDGE_FLAG_SUPPORTS_HNP);
    event->pending = !!(flags & BRIDGE_FLAG_PENDING);
    event->speed = h[2] & 3;

    switch (event->type) {
        case USB_TRANSFER_REQUEST_EVENT:
        case USB_TRANSFER_RESPONSE_EVENT: {
            usb_transfer_info_t *t = &event->info.transfer;
            t->length = (uint16_t)get16(h + 4);
            t->max_pkt_size = (uint16_t)get16(h + 6);
            t->status = (usb_transfer_status_t)h[8];
            t->address = h[9] & 0x7F;
            t->endpoint = h[10] & 0xF;
            t->type = h[11] & 7;
            t->direction = h[12] & 1;
            if (flags & BRIDGE_FLAG_HAS_BUFFER) {
                memcpy(context->buffer, context->frame + BRIDGE_HEADER_SIZE, payload_len);
                t->buffer = context->buffer;
                if (t->length > payload_len) {
                    t->length = (uint16_t)payload_len;
                }
            } else {
                t->buffer = NULL;
            }
            break;
        }
        case USB_TIMER_EVENT:
            event->info.timer.mode = (usb_timer_mode_t)h[13];
            event->info.timer.useconds = get32(h + 16);
            break;
        default:
            break;
    }
    return USB_SUCCESS;
}

int usb_bridge_device(usb_event_t *event) {
    bridge_context_t *context = event->context;
    usb_event_type_t type = event->type;
    int error;

    if (type == USB_INIT_EVENT) {
        event->context = NULL;
        if (event->info.init.argc < 2) {
            event->type = USB_NO_EVENT;
            return EINVAL;
        }
        context = calloc(1, sizeof(*context));
        if (!context) {
            event->type = USB_NO_EVENT;
            return ENOMEM;
        }
        context->fd = bridge_connect(event->info.init.argv[1]);
        if (context->fd < 0) {
            gui_console_printf("[USB] Bridge: cannot connect to %s\n", event->info.init.argv[1]);
            free(context);
            event->type = USB_NO_EVENT;
            return ECONNREFUSED;
        }
        event->context = context;
    }
    if (!context) {
        event->type = USB_NO_EVENT;
        return type == USB_DESTROY_EVENT ? USB_SUCCESS : EINVAL;
    }

    error = bridge_exchange(context, event);

    if (type == USB_DESTROY_EVENT || error) {
        if (error) {
            gui_console_printf("[USB] Bridge: peer connection lost (%d)\n", error);
        }
        close(context->fd);
        free(context);
        event->context = NULL;
        event->type = USB_NO_EVENT;
        if (type == USB_DESTROY_EVENT) {
            return USB_SUCCESS;
        }
    }
    return error;
}

#endif
