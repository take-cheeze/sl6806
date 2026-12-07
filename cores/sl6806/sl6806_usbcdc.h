/*
 * sl6806_usbcdc.h - a USB serial port (CDC-ACM) on the SL6806's own USB
 * controller, polled.
 *
 * The device leaves the boot ROM's USB link and comes back as 1209:0001, a
 * standard serial port: /dev/ttyACM* on Linux, a COM port on Windows, with no
 * driver. The boot ROM's link is gone until the next power-on in bootloader
 * mode, so smtlink_dump and tools/sl6806-monitor cannot reach the sketch.
 *
 * RUN_MODE=usb does all of this for a sketch: Serial is this port.
 */
#ifndef SL6806_USBCDC_H
#define SL6806_USBCDC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Takes the controller from the boot ROM, drops off the bus and comes back
 * as the serial port. */
void sl6806_usbcdc_begin(void);
/* Services the controller. Call at least every few milliseconds: the host
 * gives up on a control request it gets no answer to in 5 s. */
void sl6806_usbcdc_poll(void);
/* 1 once the host has configured the device. */
int sl6806_usbcdc_ready(void);
/* 1 while a program on the host has the port open (DTR). */
int sl6806_usbcdc_dtr(void);
/* Queues bytes for the host; returns how many fit. */
unsigned sl6806_usbcdc_write(const void *data, unsigned len);
/* The next byte from the host, or -1. */
int sl6806_usbcdc_read(void);
/* One line of counters for a status display: configured, DTR, polls, setup
 * packets, bus resets, packets in and out, bytes queued, the data TXCSR. */
int sl6806_usbcdc_describe(char *buf, unsigned len);
/* Drops off the bus. */
void sl6806_usbcdc_disconnect(void);

/* Serial (the console) over this port: begin(), then console output goes out
 * here and host input comes in through Serial.read(). yield() and delay()
 * keep the port serviced. Output waits for a host that has the port open,
 * up to SL6806_USBCDC_WAIT_MS per write; with the port closed it is dropped. */
void sl6806_usbcdc_console(void);

#ifndef SL6806_USBCDC_WAIT_MS
#define SL6806_USBCDC_WAIT_MS 100
#endif

#ifdef __cplusplus
}
#endif

#endif /* SL6806_USBCDC_H */
