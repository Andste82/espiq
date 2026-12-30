/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The two USB links of the ESP32-S31, each with a socket of its own: High-Speed (usb_driver.c), the link after a reset,
 * and USB-Serial/JTAG (jtag_driver.c). */
#ifndef ESPIQ_S31_USB_LINKS_H
#define ESPIQ_S31_USB_LINKS_H

#include "links.h"

#define S31_USB_PAYLOAD (16384u - 8u)      /* with its header a frame fills one transfer */
extern const espiq_link_t s31_usb_link;
extern const espiq_out_t s31_usb_out;

/* The link in use says so before the core asks for the capabilities. */
extern bool s31_on_jtag;

/* Memory for frames in PSRAM, 8-byte aligned, for whichever link is in use. From usb_driver.c, which starts first. */
#define S31_FRAME_BYTES (6u * 1024u * 1024u)
extern uint8_t *s31_frame_memory;

#endif
