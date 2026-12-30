/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * USB bulk through libusb. Samples have many transfers on their way at any time, so that the port never waits for this
 * program: received ones are handed out in order and started again after that. All callbacks come from the calls below.
 *
 * Without an RX stream there is only one request to read, and only if the caller waits, or from time to time: an open
 * one takes 14 % of the rate from the other direction, because the bus asks the device again and again (S31 §7). None
 * is cancelled before the port is closed: through usbipd-win that can leave the endpoint blocked.
 */
#include <libusb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "espiq/proto.h"
#include "link.h"

#define VID_ESPRESSIF 0x303a
#define RX_TRANSFERS  64            /* 25 ms at 40 MB/s */
#define RX_BYTES      16384
#define TX_TRANSFERS  32
#define TX_BYTES      16384
#define PACKET        512
#define SELDOM_MS     20            /* between two requests if the caller does not wait */
#define CLOSE_MS      1000

typedef struct {
    struct libusb_transfer *t;
    uint8_t *data;
    bool busy;                      /* libusb has it */
} slot_t;

struct usb_link {
    libusb_context *ctx;
    libusb_device_handle *h;
    int interface;
    bool failed;
    slot_t rx[RX_TRANSFERS], tx[TX_TRANSFERS];
    unsigned rx_next, tx_next;      /* the oldest one of each */
    unsigned rx_asked;              /* so many from rx_next on are with libusb or hold data */
    bool rx_out;                    /* the caller has the data of rx[rx_next] */
    bool receiving;
    long long heard_ms;
};

/* ---------- finding devices ---------- */

typedef struct { int number; uint8_t in, out; } interface_t;

static bool find_interface(libusb_device *dev, interface_t *found)
{
    struct libusb_device_descriptor dd;
    struct libusb_config_descriptor *c;
    if (libusb_get_device_descriptor(dev, &dd) || dd.idVendor != VID_ESPRESSIF ||
        libusb_get_active_config_descriptor(dev, &c)) return false;
    bool ok = false;
    for (int i = 0; i < c->bNumInterfaces && !ok; i++) {
        const struct libusb_interface_descriptor *d = c->interface[i].altsetting;
        if (d->bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC || d->bInterfaceSubClass != ESPIQ_USB_SUBCLASS ||
            d->bInterfaceProtocol != ESPIQ_USB_PROTOCOL) continue;
        *found = (interface_t){.number = d->bInterfaceNumber};
        for (int k = 0; k < d->bNumEndpoints; k++) {
            const struct libusb_endpoint_descriptor *e = &d->endpoint[k];
            if ((e->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) continue;
            *(e->bEndpointAddress & LIBUSB_ENDPOINT_IN ? &found->in : &found->out) = e->bEndpointAddress;
        }
        ok = found->in && found->out;
    }
    libusb_free_config_descriptor(c);
    return ok;
}

/* usb:<serial>, or usb:<bus>-<address> for a device this user may not open. */
static void name_of(libusb_device *dev, char *name, size_t cap)
{
    struct libusb_device_descriptor dd;
    libusb_device_handle *h;
    unsigned char serial[40];
    int n = 0;
    if (!libusb_get_device_descriptor(dev, &dd) && !libusb_open(dev, &h)) {
        n = libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, serial, sizeof serial);
        libusb_close(h);
    }
    if (n > 0) snprintf(name, cap, USB_PORT_PREFIX "%.*s", n, (const char *)serial);
    else snprintf(name, cap, USB_PORT_PREFIX "%d-%d", libusb_get_bus_number(dev), libusb_get_device_address(dev));
}

int usb_list(char (*paths)[ESPIQ_PORT_LEN], int max)
{
    libusb_context *ctx;
    libusb_device **list;
    interface_t itf;
    int n = 0;
    if (libusb_init(&ctx)) return 0;
    const ssize_t have = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < have && n < max; i++)
        if (find_interface(list[i], &itf)) name_of(list[i], paths[n++], ESPIQ_PORT_LEN);
    if (have >= 0) libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return n;
}

/* ---------- transfers ---------- */

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void LIBUSB_CALL finished(struct libusb_transfer *t) { ((slot_t *)t->user_data)->busy = false; }

static bool submit(struct usb_link *u, slot_t *s)
{
    s->busy = libusb_submit_transfer(s->t) == 0;
    u->failed |= !s->busy;
    return s->busy;
}

/* Handles events until s is free or the time is up. */
static bool wait_slot(struct usb_link *u, const slot_t *s, int timeout_ms)
{
    const long long end = now_ms() + timeout_ms;
    for (bool once = false;; once = true) {
        const long long left = end - now_ms();
        if (!s->busy || u->failed || (once && left <= 0)) return !s->busy;
        struct timeval tv = {.tv_sec = left > 0 ? left / 1000 : 0, .tv_usec = left > 0 ? left % 1000 * 1000 : 0};
        const int r = libusb_handle_events_timeout_completed(u->ctx, &tv, NULL);
        if (r && r != LIBUSB_ERROR_INTERRUPTED) u->failed = true;
    }
}

static long usb_write(link_t *l, const uint8_t *p, size_t n, int timeout_ms)
{
    struct usb_link *u = l->usb;
    slot_t *s = &u->tx[u->tx_next];
    if (n > TX_BYTES) return ESPIQ_E_IO;
    if (!wait_slot(u, s, timeout_ms)) return u->failed ? ESPIQ_E_IO : 0;
    if (s->t->length && s->t->status != LIBUSB_TRANSFER_COMPLETED && s->t->status != LIBUSB_TRANSFER_CANCELLED)
        return ESPIQ_E_IO;
    memcpy(s->data, p, n);
    s->t->length = (int)n;
    /* A frame ends with a packet that is not full; the longest one fills the transfer of the device exactly. An empty
     * packet would do as well, but does not arrive through usbipd-win: the next frame would stick to this one. */
    if (n % PACKET == 0 && n < TX_BYTES) s->data[s->t->length++] = 0;
    if (!submit(u, s)) return ESPIQ_E_IO;
    u->tx_next = (u->tx_next + 1) % TX_TRANSFERS;
    return (long)n;
}

static bool ask(struct usb_link *u, unsigned count)
{
    for (; u->rx_asked < count; u->rx_asked++)
        if (!submit(u, &u->rx[(u->rx_next + u->rx_asked) % RX_TRANSFERS])) return false;
    return true;
}

static long usb_read(link_t *l, const uint8_t **data, int timeout_ms)
{
    struct usb_link *u = l->usb;
    for (;;) {
        slot_t *s = &u->rx[u->rx_next];
        if (u->rx_out) {
            u->rx_out = false;
            u->rx_next = (u->rx_next + 1) % RX_TRANSFERS;
            u->rx_asked--;
            continue;
        }
        const bool now = timeout_ms > 0 || now_ms() - u->heard_ms >= SELDOM_MS;
        if (!ask(u, u->receiving ? RX_TRANSFERS : now)) return ESPIQ_E_IO;
        if (!u->rx_asked) return 0;
        if (!wait_slot(u, s, timeout_ms)) return u->failed ? ESPIQ_E_IO : 0;
        if (s->t->status != LIBUSB_TRANSFER_COMPLETED) return ESPIQ_E_IO;
        u->rx_out = true;
        if (!s->t->actual_length) continue;         /* the end of a transfer of whole packets */
        u->heard_ms = now_ms();
        *data = s->data;
        return s->t->actual_length;
    }
}

static void cancel(struct usb_link *u, slot_t *s, int count)
{
    const long long end = now_ms() + CLOSE_MS;
    for (int i = 0; i < count; i++)
        if (s[i].busy) libusb_cancel_transfer(s[i].t);
    for (int i = 0; i < count; i++)
        while (s[i].busy && now_ms() < end) {
            struct timeval tv = {.tv_usec = 10000};
            libusb_handle_events_timeout_completed(u->ctx, &tv, NULL);
        }
}

static void usb_receiving(link_t *l, bool on) { l->usb->receiving = on; }
static unsigned usb_open_requests(const link_t *l) { return l->usb->rx_asked; }

static void usb_drop_output(link_t *l) { cancel(l->usb, l->usb->tx, TX_TRANSFERS); }

static bool release(slot_t *s, int count)
{
    bool all = true;
    for (int i = 0; i < count; i++) {
        if (s[i].busy) { all = false; continue; }
        libusb_free_transfer(s[i].t);
        free(s[i].data);
    }
    return all;
}

static void usb_close(link_t *l)
{
    struct usb_link *u = l->usb;
    const long long end = now_ms() + CLOSE_MS;
    for (int i = 0; i < TX_TRANSFERS && !u->failed; i++)      /* the last command still has to leave */
        wait_slot(u, &u->tx[i], end > now_ms() ? (int)(end - now_ms()) : 0);
    cancel(u, u->tx, TX_TRANSFERS);
    cancel(u, u->rx, RX_TRANSFERS);
    const bool tx = release(u->tx, TX_TRANSFERS), rx = release(u->rx, RX_TRANSFERS);
    if (!tx || !rx) return;                                   /* libusb still uses them: better lost than freed */
    libusb_release_interface(u->h, u->interface);
    libusb_close(u->h);
    libusb_exit(u->ctx);
    free(u);
}

static bool prepare(struct usb_link *u, slot_t *s, int count, uint8_t ep, int bytes)
{
    for (int i = 0; i < count; i++) {
        s[i].t = libusb_alloc_transfer(0);
        s[i].data = malloc((size_t)bytes);
        if (!s[i].t || !s[i].data) return false;
        libusb_fill_bulk_transfer(s[i].t, u->h, ep, s[i].data, bytes, finished, &s[i], 0);
    }
    return true;
}

int usb_link_open(link_t *l, const char *name)
{
    static const link_ops_t ops = {usb_write, usb_read, usb_receiving, usb_open_requests, usb_drop_output, usb_close};
    struct usb_link *u = calloc(1, sizeof *u);
    libusb_device **list;
    interface_t itf = {0};
    if (!u) return ESPIQ_E_IO;
    if (libusb_init(&u->ctx)) { free(u); return ESPIQ_E_IO; }
    int r = LIBUSB_ERROR_NO_DEVICE;
    const ssize_t have = libusb_get_device_list(u->ctx, &list);
    for (ssize_t i = 0; i < have && !u->h; i++) {
        char is[ESPIQ_PORT_LEN];
        if (!find_interface(list[i], &itf)) continue;
        name_of(list[i], is, sizeof is);
        if (!strcmp(is, name)) r = libusb_open(list[i], &u->h);
    }
    if (have >= 0) libusb_free_device_list(list, 1);
    if (!r) r = libusb_claim_interface(u->h, itf.number);
    if (r) {
        if (u->h) libusb_close(u->h);
        libusb_exit(u->ctx);
        free(u);
        return r == LIBUSB_ERROR_BUSY ? ESPIQ_E_BUSY : ESPIQ_E_IO;
    }
    u->interface = itf.number;
    l->ops = &ops;
    l->usb = u;
    bool ok = prepare(u, u->tx, TX_TRANSFERS, itf.out, TX_BYTES) && prepare(u, u->rx, RX_TRANSFERS, itf.in, RX_BYTES);
    for (int i = 0; i < TX_TRANSFERS && ok; i++) u->tx[i].t->length = 0;
    if (ok) return ESPIQ_E_OK;
    usb_close(l);
    l->ops = NULL;
    return ESPIQ_E_IO;
}
