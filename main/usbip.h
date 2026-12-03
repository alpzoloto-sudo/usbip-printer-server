#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Starts the USB host stack, the Canon device tracker and the USB/IP server (TCP 3240). */
void usbip_start(void);
bool usbip_printer_present(void);
bool usbip_client_attached(void);
#include <stdint.h>
size_t usbip_state_json(char *out, size_t cap, uint32_t you);
size_t usbip_dump_log(char *out, size_t cap);
