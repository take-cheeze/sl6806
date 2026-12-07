/*
 * sl6806_usbcdc.c - USB CDC-ACM serial on the SL6806's USB controller, polled.
 * See sl6806_usbcdc.h.
 *
 * The controller at 0x40040000 is a Mentor MUSB (MUSBMHDRC): DEVCTL 0x99 at
 * +0x60, EPINFO 0x33 at +0x78, the EOF timings at +0x7C..7E, ConfigData 0x1A.
 * The boot ROM runs it through IRQ 41 (core) and IRQ 42 (DMA); taking over
 * masks both and drives the registers from sl6806_usbcdc_poll().
 */

#include "sl6806_usbcdc.h"
#include "sl6806_console.h"
#include "wiring_time.h"

#include <stdio.h>
#include <string.h>

#define USB_BASE 0x40040000u
#define R8(o) (*(volatile uint8_t *)(USB_BASE + (o)))
#define R16(o) (*(volatile uint16_t *)(USB_BASE + (o)))

/* Common registers. */
#define FADDR 0x00
#define POWER 0x01
#define INTRTX 0x02
#define INTRRX 0x04
#define INTRTXE 0x06
#define INTRRXE 0x08
#define INTRUSB 0x0A
#define INTRUSBE 0x0B
#define INDEX 0x0E
#define DEVCTL 0x60
/* Indexed by INDEX. */
#define TXMAXP 0x10
#define CSR0 0x12
#define TXCSR 0x12
#define RXMAXP 0x14
#define RXCSR 0x16
#define COUNT0 0x18
#define RXCOUNT 0x18
#define TXFIFOSZ 0x62
#define RXFIFOSZ 0x63
#define TXFIFOADD 0x64
#define RXFIFOADD 0x66
#define FIFO(ep) (0x20 + 4 * (ep))

#define POWER_SOFTCONN 0x40
#define POWER_ROM 0x41 /* SoftConn | EnableSuspendM, as the boot ROM runs it */

#define POWER_HSENAB 0x20
#define USB_RESET 0x04

#define CSR0_RXPKTRDY 0x01
#define CSR0_TXPKTRDY 0x02
#define CSR0_SENTSTALL 0x04
#define CSR0_DATAEND 0x08
#define CSR0_SETUPEND 0x10
#define CSR0_SENDSTALL 0x20
#define CSR0_SVDRXPKTRDY 0x40
#define CSR0_SVDSETUPEND 0x80
#define CSR0_FLUSHFIFO 0x100

#define TXCSR_TXPKTRDY 0x0001
#define TXCSR_FIFONOTEMPTY 0x0002
#define TXCSR_FLUSH 0x0008
#define TXCSR_SENTSTALL 0x0020
#define TXCSR_CLRDATATOG 0x0040
#define TXCSR_MODE_TX 0x2000
#define RXCSR_RXPKTRDY 0x0001
#define RXCSR_FLUSH 0x0010
#define RXCSR_SENTSTALL 0x0040
#define RXCSR_CLRDATATOG 0x0080

#define NVIC_ICER1 (*(volatile uint32_t *)0xE000E184u)
#define USB_IRQ_CORE 41
#define USB_IRQ_DMA 42

#define EP0_SIZE 64
#define EP_NOTIFY 1
#define EP_DATA 2
#define DATA_SIZE 64

/* Endpoint FIFOs in controller RAM, in 8-byte units after EP0's 64 bytes. */
#define FIFO_NOTIFY_TX 8
#define FIFO_DATA_TX 16
#define FIFO_DATA_RX 24
#define FIFOSZ_64 3 /* 8 << 3 */

/* ------------------------------------------------------------ descriptors */

static const uint8_t dev_desc[18] = {
    18, 1, 0x00, 0x02,           /* USB 2.0 */
    0x02, 0x00, 0x00,            /* class CDC at the device level */
    EP0_SIZE,
    0x09, 0x12, 0x01, 0x00,      /* VID 0x1209 (pid.codes), PID 0x0001 (test) */
    0x00, 0x01,                  /* bcdDevice 1.00 */
    1, 2, 3, 1,
};

#define CFG_LEN (9 + 9 + 5 + 5 + 4 + 5 + 7 + 9 + 7 + 7)
static const uint8_t cfg_desc[CFG_LEN] = {
    9, 2, CFG_LEN, 0, 2, 1, 0, 0x80, 50,
    /* Interface 0: communication, ACM */
    9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,
    5, 0x24, 0x00, 0x10, 0x01,             /* header, CDC 1.10 */
    5, 0x24, 0x01, 0x00, 1,                /* call management: data on 1 */
    4, 0x24, 0x02, 0x02,                   /* ACM: line coding and state */
    5, 0x24, 0x06, 0, 1,                   /* union: 0 controls 1 */
    7, 5, 0x80 | EP_NOTIFY, 0x03, 8, 0, 16,  /* interrupt IN */
    /* Interface 1: data */
    9, 4, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
    7, 5, EP_DATA, 0x02, DATA_SIZE, 0, 0,         /* bulk OUT */
    7, 5, 0x80 | EP_DATA, 0x02, DATA_SIZE, 0, 0,  /* bulk IN */
};

static const uint8_t str_lang[4] = { 4, 3, 0x09, 0x04 };

/* A USB string descriptor from ASCII, into buf. */
static unsigned string_desc(const char *s, uint8_t *buf)
{
    unsigned n = 0;
    buf[n++] = 0;
    buf[n++] = 3;
    while (*s && n < 62) {
        buf[n++] = (uint8_t)*s++;
        buf[n++] = 0;
    }
    buf[0] = (uint8_t)n;
    return n;
}

/* ------------------------------------------------------------------ state */

static struct {
    int attached;
    int configured;
    uint8_t pending_addr;
    /* EP0 IN data stage */
    const uint8_t *in_ptr;
    unsigned in_left;
    int in_zlp;
    /* EP0 OUT data stage: SET_LINE_CODING */
    int out_line_coding;
    uint8_t line_coding[7];
    uint8_t line_state;
    uint8_t str_buf[64];
    /* Rings */
    uint8_t rx[512];
    unsigned rx_head, rx_tail;
    uint8_t tx[4096];
    unsigned tx_head, tx_tail;
    int seen_reset;
    uint32_t polls, setups, resets, in_pkts, out_pkts;
    int host_gone; /* the open port stopped reading: stop waiting for it */
} g;

static void ep0_send_chunk(void)
{
    unsigned n = g.in_left > EP0_SIZE ? EP0_SIZE : g.in_left;
    unsigned i;
    uint16_t csr = CSR0_TXPKTRDY;

    for (i = 0; i < n; i++)
        R8(FIFO(0)) = g.in_ptr[i];
    g.in_ptr += n;
    g.in_left -= n;
    if (g.in_left == 0 && !(n == EP0_SIZE && g.in_zlp)) {
        csr |= CSR0_DATAEND;
        g.in_ptr = NULL;
    } else if (g.in_left == 0) {
        g.in_zlp = 0; /* the next chunk is the zero-length packet */
    }
    R16(CSR0) = csr;
}

static void ep0_in(const uint8_t *data, unsigned len, unsigned wlength)
{
    if (len > wlength)
        len = wlength;
    g.in_ptr = data;
    g.in_left = len;
    g.in_zlp = len < wlength && (len % EP0_SIZE) == 0;
    R16(CSR0) = CSR0_SVDRXPKTRDY;
    ep0_send_chunk();
}

static void configure_eps(void)
{
    R8(INDEX) = EP_NOTIFY;
    R8(TXFIFOSZ) = FIFOSZ_64;
    R16(TXFIFOADD) = FIFO_NOTIFY_TX;
    R16(TXMAXP) = 8;
    R16(TXCSR) = TXCSR_MODE_TX | TXCSR_CLRDATATOG | TXCSR_FLUSH;

    R8(INDEX) = EP_DATA;
    R8(TXFIFOSZ) = FIFOSZ_64;
    R16(TXFIFOADD) = FIFO_DATA_TX;
    R16(TXMAXP) = DATA_SIZE;
    R16(TXCSR) = TXCSR_MODE_TX | TXCSR_CLRDATATOG | TXCSR_FLUSH;
    R8(RXFIFOSZ) = FIFOSZ_64;
    R16(RXFIFOADD) = FIFO_DATA_RX;
    R16(RXMAXP) = DATA_SIZE;
    R16(RXCSR) = RXCSR_CLRDATATOG | RXCSR_FLUSH;
    R8(INDEX) = 0;
}

static void clear_toggle(uint8_t ep_addr)
{
    uint8_t ep = ep_addr & 0x0F;

    if (ep == 0 || ep > EP_DATA)
        return;
    R8(INDEX) = ep;
    if (ep_addr & 0x80)
        R16(TXCSR) = (uint16_t)(R16(TXCSR) | TXCSR_CLRDATATOG);
    else
        R16(RXCSR) = (uint16_t)(R16(RXCSR) | RXCSR_CLRDATATOG);
    R8(INDEX) = 0;
}

static void wait_ms(uint32_t ms)
{
    uint32_t start = millis();

    while (millis() - start < ms) {
    }
}

static void handle_setup(const uint8_t *s)
{
    g.setups++;
    uint8_t type = s[0], req = s[1];
    uint16_t value = (uint16_t)(s[2] | (s[3] << 8));
    uint16_t length = (uint16_t)(s[6] | (s[7] << 8));

    if ((type & 0x60) == 0x00) {
        switch (req) {
        case 6: { /* GET_DESCRIPTOR */
            uint8_t dt = (uint8_t)(value >> 8), di = (uint8_t)value;
            if (dt == 1) {
                ep0_in(dev_desc, sizeof(dev_desc), length);
                return;
            }
            if (dt == 2) {
                ep0_in(cfg_desc, sizeof(cfg_desc), length);
                return;
            }
            if (dt == 3) {
                static const char *const strs[] = { "", "SL6806", "SL6806 serial", "0001" };
                if (di == 0) {
                    ep0_in(str_lang, sizeof(str_lang), length);
                    return;
                }
                if (di < 4) {
                    unsigned n = string_desc(strs[di], g.str_buf);
                    ep0_in(g.str_buf, n, length);
                    return;
                }
            }
            break; /* device qualifier and the rest: full speed only, stall */
        }
        case 5: /* SET_ADDRESS: takes effect after the status stage */
            g.pending_addr = (uint8_t)(value & 0x7F);
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        case 9: /* SET_CONFIGURATION */
            configure_eps();
            g.configured = value != 0;
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        case 8: { /* GET_CONFIGURATION */
            static uint8_t cfg;
            cfg = (uint8_t)g.configured;
            ep0_in(&cfg, 1, length);
            return;
        }
        case 0: { /* GET_STATUS */
            static const uint8_t zero[2] = { 0, 0 };
            ep0_in(zero, 2, length);
            return;
        }
        case 1: /* CLEAR_FEATURE: an endpoint's halt restarts its data toggle */
            if ((type & 0x1F) == 2 && value == 0)
                clear_toggle(s[4]);
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        case 11: /* SET_INTERFACE restarts every toggle on the host side */
            clear_toggle(0x80 | EP_NOTIFY);
            clear_toggle(0x80 | EP_DATA);
            clear_toggle(EP_DATA);
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        case 3: /* SET_FEATURE */
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        default:
            break;
        }
    } else if ((type & 0x60) == 0x20) { /* class */
        switch (req) {
        case 0x20: /* SET_LINE_CODING */
            g.out_line_coding = 1;
            R16(CSR0) = CSR0_SVDRXPKTRDY;
            return;
        case 0x21: /* GET_LINE_CODING */
            ep0_in(g.line_coding, 7, length);
            return;
        case 0x22: /* SET_CONTROL_LINE_STATE */
            g.line_state = (uint8_t)value;
            g.host_gone = 0;
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        default:
            break;
        }
    }
    R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_SENDSTALL;
}

static void ep0_event(void)
{
    uint16_t csr;

    R8(INDEX) = 0;
    csr = R16(CSR0);
    if (g.pending_addr && !(csr & CSR0_RXPKTRDY)) {
        R8(FADDR) = g.pending_addr;
        g.pending_addr = 0;
    }
    if (csr & CSR0_SENTSTALL) {
        R16(CSR0) = 0;
        g.in_ptr = NULL;
        g.out_line_coding = 0;
        return;
    }
    if (csr & CSR0_SETUPEND) {
        R16(CSR0) = CSR0_SVDSETUPEND;
        g.in_ptr = NULL;
        g.out_line_coding = 0;
    }
    if (csr & CSR0_RXPKTRDY) {
        unsigned n = R16(COUNT0) & 0x7F, i;
        uint8_t buf[64];
        for (i = 0; i < n && i < sizeof(buf); i++)
            buf[i] = R8(FIFO(0));
        if (g.out_line_coding) {
            memcpy(g.line_coding, buf, n < 7 ? n : 7);
            g.out_line_coding = 0;
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_DATAEND;
            return;
        }
        if (n == 8)
            handle_setup(buf);
        else
            R16(CSR0) = CSR0_SVDRXPKTRDY | CSR0_SENDSTALL;
        return;
    }
    if (g.in_ptr && !(csr & CSR0_TXPKTRDY))
        ep0_send_chunk();
}

static void bus_reset(void)
{
    g.resets++;
    g.configured = 0;
    g.pending_addr = 0;
    g.in_ptr = NULL;
    g.out_line_coding = 0;
    R8(FADDR) = 0;
    configure_eps();
}

/* ------------------------------------------------------------------- API */

void sl6806_usbcdc_begin(void)
{
    memset(&g, 0, sizeof(g));
    g.line_coding[0] = 0x00; /* 115200 8N1 */
    g.line_coding[1] = 0xC2;
    g.line_coding[2] = 0x01;
    g.line_coding[6] = 8;

    NVIC_ICER1 = (1u << (USB_IRQ_CORE - 32)) | (1u << (USB_IRQ_DMA - 32));
    R8(POWER) = 0; /* SoftConn off: the host sees the ROM's device leave (ROM 0x53DC) */
    wait_ms(100);
    (void)R8(INTRUSB);
    (void)R16(INTRTX);
    (void)R16(INTRRX);
    R16(INTRTXE) = (1u << 0) | (1u << EP_NOTIFY) | (1u << EP_DATA);
    R16(INTRRXE) = (1u << EP_DATA);
    R8(INTRUSBE) = USB_RESET;
    R8(FADDR) = 0;
    bus_reset();
    R8(POWER) = POWER_ROM; /* SoftConn back on (ROM 0x53A0), full speed */
    g.attached = 1;
}

void sl6806_usbcdc_poll(void)
{
    uint8_t usb = R8(INTRUSB);
    uint16_t tx = R16(INTRTX);
    uint16_t rx = R16(INTRRX);

    g.polls++;

    if (usb & USB_RESET) {
        g.seen_reset = 1;
        bus_reset();
    }
    if (tx & 1u)
        ep0_event();

    if (!g.configured)
        return;

    R8(INDEX) = EP_DATA;
    {
        uint16_t csr = R16(RXCSR);
        (void)rx;
        if (csr & RXCSR_RXPKTRDY) {
            unsigned n = R16(RXCOUNT), i;
            unsigned room = (g.rx_tail - g.rx_head - 1u) % sizeof(g.rx);
            if (n <= room) {
                for (i = 0; i < n; i++) {
                    g.rx[g.rx_head] = R8(FIFO(EP_DATA));
                    g.rx_head = (g.rx_head + 1u) % sizeof(g.rx);
                }
                R16(RXCSR) = csr & ~RXCSR_RXPKTRDY;
                g.out_pkts++;
            }
        }
        if (csr & RXCSR_SENTSTALL)
            R16(RXCSR) = csr & ~RXCSR_SENTSTALL;
    }
    {
        uint16_t csr = R16(TXCSR);
        if (!(csr & TXCSR_TXPKTRDY) && g.tx_head != g.tx_tail) {
            unsigned n = 0;
            while (n < DATA_SIZE && g.tx_tail != g.tx_head) {
                R8(FIFO(EP_DATA)) = g.tx[g.tx_tail];
                g.tx_tail = (g.tx_tail + 1u) % sizeof(g.tx);
                n++;
            }
            R16(TXCSR) = (uint16_t)((csr & ~TXCSR_SENTSTALL) | TXCSR_TXPKTRDY);
            g.in_pkts++;
        }
        if (g.tx_head == g.tx_tail)
            g.host_gone = 0; /* it is reading again */
    }
    R8(INDEX) = 0;
}

int sl6806_usbcdc_ready(void)
{
    return g.configured;
}

unsigned sl6806_usbcdc_write(const void *data, unsigned len)
{
    const uint8_t *p = (const uint8_t *)data;
    unsigned n = 0;

    while (n < len) {
        unsigned next = (g.tx_head + 1u) % sizeof(g.tx);
        if (next == g.tx_tail)
            break;
        g.tx[g.tx_head] = p[n++];
        g.tx_head = next;
    }
    return n;
}

int sl6806_usbcdc_read(void)
{
    int c;

    if (g.rx_tail == g.rx_head)
        return -1;
    c = g.rx[g.rx_tail];
    g.rx_tail = (g.rx_tail + 1u) % sizeof(g.rx);
    return c;
}

int sl6806_usbcdc_describe(char *buf, unsigned len)
{
    uint16_t txcsr;

    R8(INDEX) = EP_DATA;
    txcsr = R16(TXCSR);
    R8(INDEX) = 0;
    return snprintf(buf, len, "usb c%d d%d p%lu s%lu r%lu i%lu o%lu q%u t%04x",
                    g.configured, g.line_state & 1, (unsigned long)g.polls,
                    (unsigned long)g.setups, (unsigned long)g.resets,
                    (unsigned long)g.in_pkts, (unsigned long)g.out_pkts,
                    (g.tx_head - g.tx_tail) % (unsigned)sizeof(g.tx), txcsr);
}

int sl6806_usbcdc_dtr(void)
{
    return g.configured && (g.line_state & 1u);
}

/* Off the bus, and the controller left with nothing pending: the boot ROM's
 * USB reset (0x4EB0) flushes every FIFO and waits, unbounded, for each
 * endpoint's packet-ready bit to clear, and on endpoint 0 the bit it writes
 * does not flush - a setup packet left there would hang it. */
void sl6806_usbcdc_disconnect(void)
{
    unsigned ep;

    R8(POWER) = 0;
    wait_ms(10);
    R8(INDEX) = 0;
    if (R16(CSR0) & CSR0_RXPKTRDY)
        R16(CSR0) = CSR0_SVDRXPKTRDY;
    R16(CSR0) = CSR0_FLUSHFIFO;
    for (ep = 1; ep < 4; ep++) {
        R8(INDEX) = (uint8_t)ep;
        if (R16(TXCSR) & (TXCSR_TXPKTRDY | TXCSR_FIFONOTEMPTY))
            R16(TXCSR) = (uint16_t)(R16(TXCSR) | TXCSR_FLUSH);
        if (R16(RXCSR) & RXCSR_RXPKTRDY)
            R16(RXCSR) = RXCSR_FLUSH;
    }
    R8(INDEX) = 0;
    (void)R8(INTRUSB);
    (void)R16(INTRTX);
    (void)R16(INTRRX);
    g.configured = 0;
}

/* ---------------------------------------------------------------- console */

static void console_sink(const uint8_t *buf, size_t len)
{
    uint32_t start = millis();

    sl6806_usbcdc_poll();

    while (len) {
        unsigned n = sl6806_usbcdc_write(buf, (unsigned)len);
        buf += n;
        len -= n;
        if (!len || !sl6806_usbcdc_dtr() || g.host_gone)
            break;
        if (millis() - start >= SL6806_USBCDC_WAIT_MS) {
            g.host_gone = 1;
            break;
        }
        sl6806_usbcdc_poll();
    }
}

static void console_service(void)
{
    int c;

    sl6806_usbcdc_poll();
    while ((c = sl6806_usbcdc_read()) >= 0) {
        uint8_t b = (uint8_t)c;
        sl6806_console_feed(&b, 1);
    }
}

void sl6806_usbcdc_console(void)
{
    uint32_t start;

    sl6806_usbcdc_begin();
    /* A host resets the bus within milliseconds of the connect; stay until it
     * has configured the port, so a sketch busy in setup() cannot starve the
     * enumeration. With no host (a charger, a battery) carry on. */
    start = millis();
    while (!g.configured && millis() - start < (g.seen_reset ? 3000u : 1000u))
        sl6806_usbcdc_poll();
    sl6806_console_set_sink(console_sink);
    sl6806_yield_hook = console_service;
}
