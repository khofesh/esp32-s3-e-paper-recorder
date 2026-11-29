#ifndef USB_LINK_H
#define USB_LINK_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Installs the USB-Serial/JTAG driver and starts the protocol task. */
esp_err_t usb_link_init(void);

/* True while the host is sending SOF frames (cable in, host awake). */
bool usb_link_connected(void);

/* Sends "@AN {"t":"dismissed","id":...}" to the host. */
void usb_link_send_dismissed(const char *id);

#ifdef __cplusplus
}
#endif

#endif
