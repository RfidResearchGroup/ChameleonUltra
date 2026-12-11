#ifndef USB_CCID_H
#define USB_CCID_H

#include <stdbool.h>
#include <stdint.h>

/*
 * USB CCID (smart card reader class) interface for the Chameleon Ultra.
 *
 * Off by default, enabled with the "USB CCID" setting (hw settings ccid).
 * When enabled and a USB host has configured the device, the Chameleon switches
 * to reader mode and offers a contactless reader to the host's PC/SC stack,
 * next to the existing CDC serial port: ISO14443-4A (T=CL) smart cards such
 * as ID or EMV cards, and MIFARE Classic / Ultralight memory cards through
 * PC/SC part 3 pseudo-APDUs. Unplugging, or only charging, restores tag emulation as before.
 */

// Append the CCID class to app_usbd. Call after app_usbd_init().
void usb_ccid_init(void);

// Main loop worker: handles CCID messages and card polling.
void usb_ccid_process(void);

// A CDC/BLE command is about to use the reader: pause polling for a while.
void usb_ccid_note_reader_command(uint16_t cmd);

// Something else (e.g. a button function) is about to use the reader.
void usb_ccid_reader_taken(void);

// The host changed the device mode with DATA_CMD_CHANGE_DEVICE_MODE.
void usb_ccid_mode_changed_by_host(bool reader_mode);

#endif
