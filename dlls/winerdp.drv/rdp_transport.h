/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 */

#ifndef __WINE_RDP_TRANSPORT_H
#define __WINE_RDP_TRANSPORT_H

#include "framebuffer.h"

/* No Wine/WinPR ABI types cross this boundary. */
struct rdp_transport;
enum rdp_input_kind { RDP_INPUT_RESET, RDP_INPUT_SCAN, RDP_INPUT_UNICODE,
                      RDP_INPUT_MOUSE, RDP_INPUT_EXT_MOUSE, RDP_INPUT_SYNC };
struct rdp_input_event
{
    uint16_t kind, flags, code, x, y;
    uint64_t queued_ns;
};

int rdp_transport_probe(void);
int rdp_transport_requested(void);
struct rdp_transport *rdp_transport_start(uint32_t width, uint32_t height, const char *endpoint);
void rdp_transport_stop(struct rdp_transport *transport);
void rdp_transport_disconnect(struct rdp_transport *transport);
unsigned int rdp_transport_port(struct rdp_transport *transport);
void rdp_transport_publish(struct rdp_transport *transport, const struct rdp_framebuffer *frame);
/* Owner takes a request and completes it with a replacement buffer (moved
 * into the transport) or NULL on failure. */
int rdp_transport_take_resize(struct rdp_transport *transport, uint32_t *width, uint32_t *height);
void rdp_transport_finish_resize(struct rdp_transport *transport, struct rdp_framebuffer *latest);
/* Single Wine input consumer. Wait briefly for input and return dimensions
 * from the same transport lock as the queued event. */
int rdp_transport_next_input(struct rdp_transport *transport, struct rdp_input_event *event,
                             uint32_t *width, uint32_t *height);

#endif
