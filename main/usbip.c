/*
 * Minimal USB/IP server (protocol 1.1.1) for ESP32-S3 USB host.
 *
 * Exports one Canon USB device (VID 0x04A9) to a USB/IP client (e.g. usbip-win2),
 * so the real Canon CAPT driver on the PC talks to the printer as if it were local.
 *
 * Threading model (ESP-IDF requires client API calls from the client task):
 *   tcp_task    : accepts connections, parses USB/IP, feeds cmd_q, runs synchronous bulk OUT.
 *   client_task : owns the USB host client; executes cmd_q, completes transfers.
 *   tx_task     : the only writer of the TCP socket (sends RET_SUBMIT / RET_UNLINK).
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "usb/usb_host.h"

#include "usbip.h"

static const char *TAG = "usbip";

#define FILTER_VID        0x0000   /* 0 = any vendor; the device is picked by USB class (Printer, 07) */
#define FILTER_PID        0x0000   /* 0 = any product */
#define BIG_DATA_BYTES        128     /* OUT blocks larger than this count as print data (status polls are tiny) */
#define USBIP_PORT        3240
#define USBIP_VERSION     0x0111
#define BUSID             "1-1"
#define CHUNK             4096
#define MAX_INFLIGHT      32
#define MAX_IFACES        8
#define OUT_WAIT_MS       60000

#define OP_REQ_IMPORT   0x8003
#define OP_REP_IMPORT   0x0003
#define OP_REQ_DEVLIST  0x8005
#define OP_REP_DEVLIST  0x0005
#define CMD_SUBMIT      1
#define CMD_UNLINK      2
#define RET_SUBMIT      3
#define RET_UNLINK      4

typedef struct urb {
    struct sess *s;             /* owning USB/IP session */
    bool requeue;               /* hardware IN cancelled because the printer moved to another PC */
    uint32_t seq, dir, ep, session;
    int kind;                   /* 0 = RET_SUBMIT, 1 = RET_UNLINK */
    uint32_t unlink_cmd_seq;
    bool unlinked;
    bool sync_mode;
    uint8_t setup[8];
    int local_op;               /* 0 none, 1 SET_CONFIGURATION (acked locally) */
    bool pre_clear;             /* CLEAR_FEATURE(ENDPOINT_HALT): reset host endpoint state first */
    uint32_t local_a;
    uint32_t req_len;
    uint32_t data_off;
    usb_transfer_t *xfer;
    SemaphoreHandle_t sync;
    int xstatus;
    uint32_t xactual;
    int32_t status;
    uint32_t actual;
} urb_t;

enum { C_SUBMIT, C_UNLINK, C_ABORT_SESS, C_FLUSH_EP };
typedef struct { uint8_t type; urb_t *u; uint32_t a, b; struct sess *sp; bool bulk_only; } cmd_t;

static usb_host_client_handle_t g_client;
static usb_device_handle_t g_dev;
static bool g_gone_pending;
static bool g_seen_new_dev, g_scanned;
static SemaphoreHandle_t g_mtx;
static QueueHandle_t cmd_q, tx_q, ev_q;
static urb_t *g_inflight[MAX_INFLIGHT];

static uint8_t g_devblob[312];
static uint8_t g_ifaceblob[MAX_IFACES * 4];
static int g_nif;
static uint8_t g_claimed[MAX_IFACES];
static int g_nclaimed;
static uint16_t g_mps[32];
static uint8_t g_ep0mps = 64;
static uint8_t g_devdesc_cache[18];
static uint8_t g_cfgdesc_cache[512];
static int g_cfgdesc_len;
static volatile bool g_present;

typedef struct { int ev; uint8_t addr; usb_device_handle_t hdl; } ev_t;

#define MAX_SESS      3
#define VREPLY_MAX    512
#define HELD_MAX      4
#define SWAP_QUIET_MS 500      /* active PC must have sent nothing to the printer for this long before a hand-over */
#define SWAP_FORCE_MS 120000   /* ...or 120 s without any data while a job is "running" (hung PC) */
#define RC_FRESH_MS   30000    /* cached printer replies are served to parked PCs for this long */

typedef struct sess {
    volatile bool used, imported, waiting;
    int fd;
    volatile uint32_t gen;
    uint32_t ip, wait_since;
    struct { uint8_t hdr[4]; int hpos; uint32_t remain; bool ok; } cp;   /* CAPT OUT-stream tracker */
    volatile bool job_active;
    uint16_t last_cmd;
    uint32_t last_out_ms, last_data_ms;
    uint8_t vreply[VREPLY_MAX];     /* reply prepared for a parked PC */
    uint16_t vreply_len;
    bool vreply_ready;
    urb_t *held_in[HELD_MAX];       /* IN URBs of a parked PC waiting for a reply */
    int nheld;
} sess_t;

static sess_t g_s[MAX_SESS];
static sess_t *volatile g_active;   /* the PC that is wired to the printer right now */
static SemaphoreHandle_t g_vmtx;
typedef struct { uint16_t op, len; uint32_t ms; uint8_t d[VREPLY_MAX]; } rc_t;
static rc_t g_rc[8];                /* last real reply per CAPT status command */
static int g_listen_fd = -1;
static volatile uint32_t g_polls;   /* periodic status polls seen (not logged) */
static sess_t *g_run_s;
static uint16_t g_run_cmd;
static uint32_t g_run_cnt, g_run_bytes;
static char g_log[4096];
static size_t g_log_len;
static SemaphoreHandle_t g_logmtx;

static uint32_t now_ms(void) { return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS); }

static void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_line(const char *fmt, ...)
{
    char line[96];
    int n = snprintf(line, sizeof(line), "%lu.%01lus ", (unsigned long)(now_ms() / 1000), (unsigned long)((now_ms() % 1000) / 100));
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    ESP_LOGI(TAG, "%.*s", n - 1, line);
    if (!g_logmtx) return;
    xSemaphoreTake(g_logmtx, portMAX_DELAY);
    if (g_log_len + (size_t)n > sizeof(g_log)) {
        size_t half = sizeof(g_log) / 2;
        memmove(g_log, g_log + half, g_log_len - half);
        g_log_len -= half;
    }
    memcpy(g_log + g_log_len, line, (size_t)n);
    g_log_len += (size_t)n;
    xSemaphoreGive(g_logmtx);
}

static const char *capt_name(uint16_t c)
{
    switch (c) {
    case 0xA0A0: return "NOP"; case 0xA0A1: return "INPUT_STATUS"; case 0xA0A8: return "EXT_STATUS";
    case 0xA1A0: return "IEEE1284_ID"; case 0xA1A1: return "PRINTER_INFO"; case 0xA2A0: return "RESERVE_UNIT";
    case 0xA3A2: return "START_0"; case 0xC0A0: return "VIDEO_DATA"; case 0xC0A4: return "BLACK_END";
    case 0xD0A0: return "BEGIN_PAGE"; case 0xD0A1: return "BEGIN_DATA"; case 0xD0A2: return "END_PAGE";
    case 0xD0A4: return "BLACK_PLANE"; case 0xD0A9: return "MULTI"; case 0xE0A0: return "BASIC_STATUS";
    case 0xE0A2: return "CLEAR_ERROR"; case 0xE0A5: return "GO_ONLINE"; case 0xE0A6: return "GO_OFFLINE";
    case 0xE0A7: return "START_PRINT"; case 0xE0A9: return "RELEASE_UNIT"; case 0xE1A1: return "SET_JOB_INFO2";
    default: return "?";
    }
}

static unsigned tag(const sess_t *x) { return x ? (unsigned)((x->ip >> 24) & 0xFF) : 0u; }

static void run_flush(void)
{
    if (g_run_cnt)
        log_line(".%u OUT %02X %02X %s x%lu (%lu B)", tag(g_run_s), g_run_cmd & 0xFF, g_run_cmd >> 8, capt_name(g_run_cmd),
                 (unsigned long)g_run_cnt, (unsigned long)g_run_bytes);
    g_run_cnt = 0;
}

static void capt_packet(sess_t *x, uint16_t cmd, uint16_t len)
{
    x->last_cmd = cmd;
    if (cmd == 0xA0A4 || cmd == 0xA0A8 || cmd == 0xA0A1 || cmd == 0xA0A0 || cmd == 0xE0A0) { g_polls++; return; }
    if (g_run_cnt && cmd == g_run_cmd && x == g_run_s) { g_run_cnt++; g_run_bytes += len; }
    else { run_flush(); g_run_s = x; g_run_cmd = cmd; g_run_cnt = 1; g_run_bytes = len; }
    if (cmd == 0xA2A0) { x->job_active = true; run_flush(); }
    else if (cmd == 0xE0A9) { x->job_active = false; run_flush(); }
}

static void capt_reset(sess_t *x) { memset(&x->cp, 0, sizeof(x->cp)); x->cp.ok = true; x->job_active = false; x->last_cmd = 0; }

static void capt_feed(sess_t *x, const uint8_t *d, uint32_t n)
{
    uint32_t i = 0;
    while (i < n && x->cp.ok) {
        if (x->cp.remain == 0) {
            x->cp.hdr[x->cp.hpos++] = d[i++];
            if (x->cp.hpos == 4) {
                uint16_t cmd = (uint16_t)(x->cp.hdr[0] | (x->cp.hdr[1] << 8));
                uint16_t len = (uint16_t)(x->cp.hdr[2] | (x->cp.hdr[3] << 8));
                x->cp.hpos = 0;
                if (len < 4) { x->cp.ok = false; run_flush(); log_line(".%u CAPT parser lost sync (cmd %04X len %u)", tag(x), cmd, len); return; }
                x->cp.remain = (uint32_t)len - 4;
                capt_packet(x, cmd, len);
            }
        } else {
            uint32_t t = n - i < x->cp.remain ? n - i : x->cp.remain;
            x->cp.remain -= t;
            i += t;
        }
    }
}

/* ---- cache of real printer replies, used to answer the status polls of parked PCs ---- */
static bool is_status_op(uint16_t op)
{
    switch (op) {
    case 0xA0A0: case 0xA0A1: case 0xA0A4: case 0xA0A8: case 0xA1A0: case 0xA1A1: case 0xE0A0: return true;
    default: return false;
    }
}

static void rc_store(uint16_t op, const uint8_t *d, uint32_t n)
{
    if (!is_status_op(op) || n < 4 || n > VREPLY_MAX) return;
    int slot = -1, oldest = 0;
    for (int i = 0; i < 8; i++) {
        if (g_rc[i].len && g_rc[i].op == op) { slot = i; break; }
        if (!g_rc[i].len) { if (slot < 0) slot = i; }
        else if ((int32_t)(g_rc[i].ms - g_rc[oldest].ms) < 0) oldest = i;
    }
    if (slot < 0) slot = oldest;
    memcpy(g_rc[slot].d, d, n);
    g_rc[slot].op = op;
    g_rc[slot].ms = now_ms();
    g_rc[slot].len = (uint16_t)n;
}

static const rc_t *rc_get(uint16_t op)
{
    for (int i = 0; i < 8; i++)
        if (g_rc[i].len && g_rc[i].op == op &&
            (op == 0xA1A0 || op == 0xA1A1 || (uint32_t)(now_ms() - g_rc[i].ms) < RC_FRESH_MS)) return &g_rc[i];
    return NULL;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static int ep_index(uint8_t addr) { return (addr & 0x0F) | ((addr & 0x80) ? 16 : 0); }

static bool read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n > 0) {
        int r = recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}

static bool write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n > 0) {
        int r = send(fd, p, n, 0);
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}

static bool drain(int fd, size_t n)
{
    uint8_t tmp[256];
    while (n > 0) {
        size_t c = n > sizeof(tmp) ? sizeof(tmp) : n;
        if (!read_full(fd, tmp, c)) return false;
        n -= c;
    }
    return true;
}

static int32_t map_status(usb_transfer_status_t s)
{
    switch (s) {
    case USB_TRANSFER_STATUS_COMPLETED: return 0;
    case USB_TRANSFER_STATUS_STALL:     return -EPIPE;
    case USB_TRANSFER_STATUS_CANCELED:  return -ECONNRESET;
    case USB_TRANSFER_STATUS_NO_DEVICE: return -ENODEV;
    case USB_TRANSFER_STATUS_TIMED_OUT: return -ETIMEDOUT;
    case USB_TRANSFER_STATUS_OVERFLOW:  return -EOVERFLOW;
    default:                            return -EIO;
    }
}

/* ---------- urb lifecycle ---------- */
static urb_t *urb_new(sess_t *x)
{
    urb_t *u = calloc(1, sizeof(*u));
    if (u) { u->s = x; u->session = x->gen; }
    return u;
}

static void urb_free(urb_t *u)
{
    if (!u) return;
    if (u->xfer) usb_host_transfer_free(u->xfer);
    if (u->sync) vSemaphoreDelete(u->sync);
    free(u);
}

static void urb_send(urb_t *u)
{
    if (!u->s || u->session != u->s->gen || xQueueSend(tx_q, &u, pdMS_TO_TICKS(200)) != pdTRUE) urb_free(u);
}

static bool inflight_add(urb_t *u)
{
    bool ok = false;
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    for (int i = 0; i < MAX_INFLIGHT; i++) if (!g_inflight[i]) { g_inflight[i] = u; ok = true; break; }
    xSemaphoreGive(g_mtx);
    return ok;
}

static void inflight_remove(urb_t *u)
{
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    for (int i = 0; i < MAX_INFLIGHT; i++) if (g_inflight[i] == u) g_inflight[i] = NULL;
    xSemaphoreGive(g_mtx);
}

static urb_t *inflight_find(uint32_t seq, const sess_t *x)
{
    urb_t *r = NULL;
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    for (int i = 0; i < MAX_INFLIGHT; i++) if (g_inflight[i] && g_inflight[i]->seq == seq && g_inflight[i]->s == x) r = g_inflight[i];
    xSemaphoreGive(g_mtx);
    return r;
}

/* ---------- parked PCs: virtual bulk endpoints ---------- */
static void v_deliver(sess_t *x)   /* g_vmtx must be held */
{
    if (!x->vreply_ready || x->nheld == 0) return;
    urb_t *u = x->held_in[0];
    for (int i = 1; i < x->nheld; i++) x->held_in[i - 1] = x->held_in[i];
    x->nheld--;
    uint32_t n = x->vreply_len;
    if (n > u->req_len) n = u->req_len;
    if (u->xfer && n > (uint32_t)u->xfer->data_buffer_size) n = (uint32_t)u->xfer->data_buffer_size;
    if (u->xfer) memcpy(u->xfer->data_buffer, x->vreply, n);
    u->status = 0;
    u->actual = n;
    u->data_off = 0;
    x->vreply_ready = false;
    urb_send(u);
}

static void v_set_reply(sess_t *x, const rc_t *rc)
{
    xSemaphoreTake(g_vmtx, portMAX_DELAY);
    memcpy(x->vreply, rc->d, rc->len);
    x->vreply_len = rc->len;
    x->vreply_ready = true;
    v_deliver(x);
    xSemaphoreGive(g_vmtx);
}

static void park_in(sess_t *x, urb_t *u)   /* keep a bulk IN URB of a parked PC pending */
{
    bool held = false;
    xSemaphoreTake(g_vmtx, portMAX_DELAY);
    if (u->session == x->gen && x->nheld < HELD_MAX) { x->held_in[x->nheld++] = u; held = true; v_deliver(x); }
    xSemaphoreGive(g_vmtx);
    if (!held) { u->status = -EBUSY; u->actual = 0; urb_send(u); }
}

static void flush_ep(uint8_t addr)
{
    if (!g_dev) return;
    (void)usb_host_endpoint_halt(g_dev, addr);
    (void)usb_host_endpoint_flush(g_dev, addr);
    (void)usb_host_endpoint_clear(g_dev, addr);
}

/* Runs in the client task. */
static void urb_complete_async(urb_t *u)
{
    inflight_remove(u);
    if (u->requeue && u->xfer && u->xfer->status == USB_TRANSFER_STATUS_CANCELED && !u->unlinked) {
        u->requeue = false;       /* the printer moved to another PC: keep this IN pending virtually */
        park_in(u->s, u);
        return;
    }
    if (u->xfer) {
        u->status = map_status(u->xfer->status);
        if (u->ep == 0) {
            u->actual = u->xfer->actual_num_bytes > 8 ? (uint32_t)u->xfer->actual_num_bytes - 8 : 0;
            if (!u->dir && u->status == 0) u->actual = u->req_len;
        } else {
            u->actual = (uint32_t)u->xfer->actual_num_bytes;
        }
        if (u->actual > u->req_len) u->actual = u->req_len;
        if (u->ep != 0 && u->dir == 1 && u->status == 0 && u->actual >= 4 && u->s) {
            const uint8_t *d = u->xfer->data_buffer;
            uint16_t op = (uint16_t)(d[0] | (d[1] << 8));
            rc_store(is_status_op(op) ? op : u->s->last_cmd, d, u->actual);
        }
    }
    if (u->unlinked) {
        u->kind = 1;
        u->seq = u->unlink_cmd_seq;
        u->status = -ECONNRESET;
        u->actual = 0;
    }
    urb_send(u);
}

static void xfer_cb(usb_transfer_t *x)
{
    urb_t *u = x->context;
    if (u->sync_mode) {
        u->xstatus = x->status;
        u->xactual = (uint32_t)x->actual_num_bytes;
        xSemaphoreGive(u->sync);
        return;
    }
    urb_complete_async(u);
}

static void fail_local(urb_t *u, int32_t err)
{
    if (u->sync_mode) {
        u->xstatus = USB_TRANSFER_STATUS_NO_DEVICE;
        u->xactual = 0;
        xSemaphoreGive(u->sync);
    } else {
        inflight_remove(u);
        u->status = err;
        u->actual = 0;
        urb_send(u);
    }
}

static void do_local_op(urb_t *u)
{
    u->status = 0;
    u->actual = 0;
    urb_send(u);
}

static void do_submit(urb_t *u)
{
    if (!g_dev) { fail_local(u, -ENODEV); return; }
    if (u->local_op) { do_local_op(u); return; }
    if (u->pre_clear) flush_ep((uint8_t)u->local_a);
    usb_transfer_t *x = u->xfer;
    x->device_handle = g_dev;
    x->bEndpointAddress = (u->ep == 0) ? 0 : (uint8_t)((u->ep & 0x0F) | (u->dir ? 0x80 : 0));
    x->callback = xfer_cb;
    x->context = u;
    x->timeout_ms = 0;
    x->flags = 0;
    esp_err_t e = (u->ep == 0) ? usb_host_transfer_submit_control(g_client, x) : usb_host_transfer_submit(x);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "submit ep%u failed: %s", (unsigned)u->ep, esp_err_to_name(e));
        fail_local(u, -EIO);
    }
}

static void do_unlink(urb_t *reply, uint32_t target_seq)
{
    urb_t *t = inflight_find(target_seq, reply->s);
    if (t && !t->sync_mode) {
        t->unlinked = true;
        t->unlink_cmd_seq = reply->seq;
        flush_ep((uint8_t)((t->ep & 0x0F) | (t->dir ? 0x80 : 0)));
        urb_free(reply);
    } else {
        reply->kind = 1;
        reply->status = 0;
        urb_send(reply);
    }
}

static void do_abort_sess(const sess_t *x, bool bulk_only)
{
    uint8_t eps[MAX_INFLIGHT];
    int n = 0;
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    for (int i = 0; i < MAX_INFLIGHT; i++) {
        urb_t *u = g_inflight[i];
        if (u && u->s == x && !u->sync_mode && (!bulk_only || (u->ep != 0 && u->dir == 1)))
            eps[n++] = (uint8_t)((u->ep & 0x0F) | (u->dir ? 0x80 : 0));
    }
    xSemaphoreGive(g_mtx);
    for (int i = 0; i < n; i++) flush_ep(eps[i]);
}

static void cmd_push(uint8_t type, urb_t *u, uint32_t a, uint32_t b)
{
    cmd_t c = { type, u, a, b, NULL, false };
    if (xQueueSend(cmd_q, &c, pdMS_TO_TICKS(1000)) != pdTRUE) {
        if (u) { if (u->sync_mode) { u->xstatus = USB_TRANSFER_STATUS_ERROR; xSemaphoreGive(u->sync); } else urb_free(u); }
        return;
    }
    if (g_client) usb_host_client_unblock(g_client);
}

static void cmd_push_abort(sess_t *x, bool bulk_only)
{
    cmd_t c = { C_ABORT_SESS, NULL, 0, 0, x, bulk_only };
    if (xQueueSend(cmd_q, &c, pdMS_TO_TICKS(1000)) == pdTRUE && g_client) usb_host_client_unblock(g_client);
}

/* ---------- who owns the printer ---------- */
static bool can_swap(void)
{
    sess_t *a = g_active;
    if (!a) return true;
    uint32_t quiet = (uint32_t)(now_ms() - a->last_out_ms);
    if (a->job_active) return quiet > SWAP_FORCE_MS && (uint32_t)(now_ms() - a->last_data_ms) > SWAP_FORCE_MS;
    return quiet > SWAP_QUIET_MS;
}

static sess_t *head_waiter(void)
{
    sess_t *best = NULL;
    for (int i = 0; i < MAX_SESS; i++)
        if (g_s[i].used && g_s[i].waiting && (!best || (int32_t)(g_s[i].wait_since - best->wait_since) < 0)) best = &g_s[i];
    return best;
}

static void swap_to(sess_t *x)
{
    xSemaphoreTake(g_mtx, portMAX_DELAY);
    sess_t *old = g_active;
    g_active = x;
    if (old && old != x)
        for (int i = 0; i < MAX_INFLIGHT; i++) {
            urb_t *u = g_inflight[i];
            if (u && u->s == old && u->ep != 0 && u->dir == 1) u->requeue = true;
        }
    xSemaphoreGive(g_mtx);
    if (old && old != x) cmd_push_abort(old, true);

    urb_t *moved[HELD_MAX];
    int nm = 0;
    xSemaphoreTake(g_vmtx, portMAX_DELAY);
    for (int i = 0; i < x->nheld; i++) moved[nm++] = x->held_in[i];
    x->nheld = 0;
    x->vreply_ready = false;
    xSemaphoreGive(g_vmtx);
    for (int k = 0; k < nm; k++) {
        moved[k]->requeue = false;
        if (inflight_add(moved[k])) cmd_push(C_SUBMIT, moved[k], 0, 0);
        else { moved[k]->status = -EBUSY; urb_send(moved[k]); }
    }
    x->last_out_ms = now_ms();
    log_line("printer handed to .%u", tag(x));
}

/* Called by a parked PC that has to talk to the real printer (job start or an unknown command). */
static bool acquire_hw(sess_t *x)
{
    if (g_active == x) return true;
    x->wait_since = now_ms() ? now_ms() : 1;
    x->waiting = true;
    log_line(".%u waits for the printer", tag(x));
    uint32_t t0 = now_ms();
    for (;;) {
        char b;
        int r = recv(x->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) || !x->used) { x->waiting = false; return false; }
        if (g_active == x) { x->waiting = false; return true; }
        if (head_waiter() == x && can_swap()) { swap_to(x); x->waiting = false; return true; }
        if ((uint32_t)(now_ms() - t0) > 30u * 60u * 1000u) { x->waiting = false; return false; }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* ---------- device tracking (client task) ---------- */
static void release_device(void)
{
    if (!g_dev) return;
    for (int i = 0; i < g_nclaimed; i++) (void)usb_host_interface_release(g_client, g_dev, g_claimed[i]);
    if (usb_host_device_close(g_client, g_dev) == ESP_OK) {
        g_dev = NULL;
        g_nclaimed = 0;
        g_gone_pending = false;
        ESP_LOGI(TAG, "Printer released");
    } else {
        g_gone_pending = true; /* retry once pending transfers are returned */
    }
}

static void on_new_dev(uint8_t addr)
{
    if (g_dev) return;
    usb_device_handle_t d = NULL;
    if (usb_host_device_open(g_client, addr, &d) != ESP_OK) return;
    const usb_device_desc_t *dd = NULL;
    if (usb_host_get_device_descriptor(d, &dd) != ESP_OK || !dd) { usb_host_device_close(g_client, d); return; }
    ESP_LOGI(TAG, "USB device at address %u: VID:PID=%04x:%04x class=%02x", addr, dd->idVendor, dd->idProduct, dd->bDeviceClass);
    if ((FILTER_VID != 0 && dd->idVendor != FILTER_VID) || (FILTER_PID != 0 && dd->idProduct != FILTER_PID)) {
        ESP_LOGI(TAG, "Device filtered out by FILTER_VID/FILTER_PID; ignoring");
        usb_host_device_close(g_client, d);
        return;
    }
    const usb_config_desc_t *cd = NULL;
    if (usb_host_get_active_config_descriptor(d, &cd) != ESP_OK || !cd) { usb_host_device_close(g_client, d); return; }
    /* Pick the device by interface class: Printer (0x07). Hubs and everything else are ignored. */
    {
        const uint8_t *q = (const uint8_t *)cd;
        int tot = cd->wTotalLength, o = 0;
        bool has_printer = false;
        while (o + 9 <= tot && q[o] >= 2) {
            if (q[o + 1] == 0x04 && q[o + 5] == 0x07) has_printer = true;
            o += q[o];
        }
        if (!has_printer) {
            ESP_LOGI(TAG, "No Printer-class interface (hub or other device); ignoring");
            usb_host_device_close(g_client, d);
            return;
        }
    }
    usb_device_info_t info;
    (void)usb_host_device_info(d, &info);

    memset(g_mps, 0, sizeof(g_mps));
    memset(g_ifaceblob, 0, sizeof(g_ifaceblob));
    g_nif = 0;
    g_nclaimed = 0;
    g_ep0mps = dd->bMaxPacketSize0 ? dd->bMaxPacketSize0 : 64;
    memcpy(g_devdesc_cache, dd, sizeof(g_devdesc_cache));
    g_cfgdesc_len = cd->wTotalLength > sizeof(g_cfgdesc_cache) ? (int)sizeof(g_cfgdesc_cache) : cd->wTotalLength;
    memcpy(g_cfgdesc_cache, cd, (size_t)g_cfgdesc_len);

    const uint8_t *p = (const uint8_t *)cd;
    int total = cd->wTotalLength, off = 0, cur_alt = 0;
    while (off + 2 <= total && p[off] >= 2) {
        uint8_t len = p[off], type = p[off + 1];
        if (type == 0x04 && off + 9 <= total) {
            cur_alt = p[off + 3];
            if (cur_alt == 0 && g_nif < MAX_IFACES) {
                g_ifaceblob[g_nif * 4 + 0] = p[off + 5];
                g_ifaceblob[g_nif * 4 + 1] = p[off + 6];
                g_ifaceblob[g_nif * 4 + 2] = p[off + 7];
                g_nif++;
                esp_err_t e = usb_host_interface_claim(g_client, d, p[off + 2], 0);
                if (e == ESP_OK) g_claimed[g_nclaimed++] = p[off + 2];
                else ESP_LOGW(TAG, "claim interface %u failed: %s", p[off + 2], esp_err_to_name(e));
            }
        } else if (type == 0x05 && cur_alt == 0 && off + 7 <= total) {
            uint16_t mps = (uint16_t)((p[off + 4] | (p[off + 5] << 8)) & 0x7FF);
            g_mps[ep_index(p[off + 2])] = mps;
            ESP_LOGI(TAG, "  endpoint 0x%02x type=%u mps=%u", p[off + 2], p[off + 3] & 3, mps);
        }
        off += len;
    }
    if (g_nclaimed == 0) {
        ESP_LOGE(TAG, "No interface could be claimed");
        usb_host_device_close(g_client, d);
        return;
    }

    memset(g_devblob, 0, sizeof(g_devblob));
    strlcpy((char *)g_devblob, "/sys/devices/platform/esp32s3/usb1/" BUSID, 256);
    strlcpy((char *)g_devblob + 256, BUSID, 32);
    put32(g_devblob + 288, 1);                 /* busnum */
    put32(g_devblob + 292, 1);                 /* devnum */
    put32(g_devblob + 296, info.speed == USB_SPEED_HIGH ? 3 : (info.speed == USB_SPEED_LOW ? 1 : 2));
    put16(g_devblob + 300, dd->idVendor);
    put16(g_devblob + 302, dd->idProduct);
    put16(g_devblob + 304, dd->bcdDevice);
    g_devblob[306] = dd->bDeviceClass;
    g_devblob[307] = dd->bDeviceSubClass;
    g_devblob[308] = dd->bDeviceProtocol;
    g_devblob[309] = cd->bConfigurationValue;
    g_devblob[310] = dd->bNumConfigurations;
    g_devblob[311] = (uint8_t)g_nif;

    g_dev = d;
    g_present = true;
    ESP_LOGI(TAG, "Printer ready for USB/IP export (busid %s, %d interface(s))", BUSID, g_nif);
}

static void on_gone(usb_device_handle_t hdl)
{
    if (hdl != g_dev) return;
    ESP_LOGW(TAG, "Printer disconnected");
    g_present = false;
    for (int i = 0; i < MAX_SESS; i++) if (g_s[i].used && g_s[i].fd >= 0) shutdown(g_s[i].fd, SHUT_RDWR);
    release_device();
}

static void client_event_cb(const usb_host_client_event_msg_t *m, void *arg)
{
    (void)arg;
    ev_t e = {0};
    if (m->event == USB_HOST_CLIENT_EVENT_NEW_DEV) { e.ev = 1; e.addr = m->new_dev.address; }
    else if (m->event == USB_HOST_CLIENT_EVENT_DEV_GONE) { e.ev = 2; e.hdl = m->dev_gone.dev_hdl; }
    else return;
    xQueueSend(ev_q, &e, 0);
}

static void lib_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t flags;
        if (usb_host_lib_handle_events(portMAX_DELAY, &flags) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void client_task(void *arg)
{
    (void)arg;
    const usb_host_client_config_t cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = { .client_event_callback = client_event_cb, .callback_arg = NULL },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&cfg, &g_client));
    ESP_LOGI(TAG, "USB client ready; waiting for a USB printer (any VID/PID), hubs are supported");
    for (;;) {
        esp_err_t err = usb_host_client_handle_events(g_client, pdMS_TO_TICKS(50));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) ESP_LOGW(TAG, "client events: %s", esp_err_to_name(err));
        ev_t e;
        while (xQueueReceive(ev_q, &e, 0) == pdTRUE) {
            if (e.ev == 1) { g_seen_new_dev = true; on_new_dev(e.addr); }
            else if (e.ev == 2) on_gone(e.hdl);
        }
        if (g_gone_pending) release_device();
        /* Known ESP-IDF edge case: NEW_DEV may not fire. If nothing was ever reported, probe addresses once. */
        if (!g_dev && !g_seen_new_dev && !g_scanned && xTaskGetTickCount() > pdMS_TO_TICKS(5500)) {
            g_scanned = true;
            for (uint8_t a = 1; a <= 10 && !g_dev; a++) on_new_dev(a);
        }
        cmd_t c;
        while (xQueueReceive(cmd_q, &c, 0) == pdTRUE) {
            switch (c.type) {
            case C_SUBMIT:    do_submit(c.u); break;
            case C_UNLINK:    do_unlink(c.u, c.a); break;
            case C_ABORT_SESS: do_abort_sess(c.sp, c.bulk_only); break;
            case C_FLUSH_EP:  flush_ep((uint8_t)c.a); break;
            }
        }
    }
}

/* ---------- TCP transmit ---------- */
static void tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        urb_t *u;
        if (xQueueReceive(tx_q, &u, portMAX_DELAY) != pdTRUE) continue;
        sess_t *sx = u->s;
        int fd = sx ? sx->fd : -1;
        if (sx && u->session == sx->gen && fd >= 0) {
            uint8_t h[48] = {0};
            put32(h, u->kind == 0 ? RET_SUBMIT : RET_UNLINK);
            put32(h + 4, u->seq);
            put32(h + 20, (uint32_t)u->status);
            bool send_data = false;
            if (u->kind == 0) {
                put32(h + 24, u->actual);
                send_data = (u->dir == 1 && u->actual > 0 && u->xfer);
            }
            bool ok = write_full(fd, h, sizeof(h));
            if (ok && send_data) ok = write_full(fd, u->xfer->data_buffer + u->data_off, u->actual);
            if (!ok) shutdown(fd, SHUT_RDWR);
        }
        urb_free(u);
    }
}

/* ---------- USB/IP request handling (tcp_task) ---------- */
static bool handle_submit(sess_t *s, const uint8_t *h)
{
    int fd = s->fd;
    uint32_t seq = get32(h + 4), dir = get32(h + 12), ep = get32(h + 16);
    uint32_t len = get32(h + 24), nisoc = get32(h + 32);
    const uint8_t *setup = h + 40;
    bool in = (dir == 1);

    urb_t *u = urb_new(s);
    if (!u) return false;
    u->seq = seq; u->dir = dir; u->ep = ep; u->req_len = len;
    memcpy(u->setup, setup, 8);

    if ((nisoc != 0 && nisoc != 0xFFFFFFFFu) || len > 0x100000u) {
        u->status = -EINVAL;
        bool ok = in || drain(fd, len);
        urb_send(u);
        return ok;
    }

    if (ep == 0) {
        uint8_t bm = setup[0], br = setup[1];
        uint16_t wv = (uint16_t)(setup[2] | (setup[3] << 8)), wi = (uint16_t)(setup[4] | (setup[5] << 8));
        if (len > 1024) {   /* CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE */
            u->status = -EINVAL;
            bool ok = in || drain(fd, len);
            urb_send(u);
            return ok;
        }
        /* GET_DESCRIPTOR(device/configuration) answered from cache (as the reference project does). */
        if (in && bm == 0x80 && br == 6 && (wv >> 8) == 1 && (wv & 0xFF) == 0 && g_present) {
            uint32_t n = len < sizeof(g_devdesc_cache) ? len : (uint32_t)sizeof(g_devdesc_cache);
            if (usb_host_transfer_alloc(8 + (n ? n : 1), 0, &u->xfer) == ESP_OK) {
                memcpy(u->xfer->data_buffer + 8, g_devdesc_cache, n);
                u->data_off = 8; u->status = 0; u->actual = n;
                urb_send(u);
                return true;
            }
        } else if (in && bm == 0x80 && br == 6 && (wv >> 8) == 2 && (wv & 0xFF) == 0 && g_present) {
            uint32_t n = len < (uint32_t)g_cfgdesc_len ? len : (uint32_t)g_cfgdesc_len;
            if (usb_host_transfer_alloc(8 + (n ? n : 1), 0, &u->xfer) == ESP_OK) {
                memcpy(u->xfer->data_buffer + 8, g_cfgdesc_cache, n);
                u->data_off = 8; u->status = 0; u->actual = n;
                urb_send(u);
                return true;
            }
        }
        /* ESP-IDF already configured the device; do not forward SET_CONFIGURATION. */
        if (bm == 0x00 && br == 9) {
            u->local_op = 1;
            if (!in && !drain(fd, len)) { urb_free(u); return false; }
            cmd_push(C_SUBMIT, u, 0, 0);
            return true;
        }
        if (bm == 0x02 && br == 1 && wv == 0) { u->pre_clear = true; u->local_a = wi; }

        size_t dlen = len;
        if (in && len > 0) {
            uint32_t m = g_ep0mps ? g_ep0mps : 64;
            dlen = ((len + m - 1) / m) * m;
        }
        if (usb_host_transfer_alloc(8 + dlen, 0, &u->xfer) != ESP_OK) {
            u->status = -ENOMEM;
            bool ok = in || drain(fd, len);
            urb_send(u);
            return ok;
        }
        memcpy(u->xfer->data_buffer, setup, 8);
        u->xfer->num_bytes = (int)(8 + dlen);
        u->data_off = 8;
        if (!in && len > 0 && !read_full(fd, u->xfer->data_buffer + 8, len)) { urb_free(u); return false; }
        if (!inflight_add(u)) { u->status = -EBUSY; urb_send(u); return true; }
        cmd_push(C_SUBMIT, u, 0, 0);
        return true;
    }

    uint32_t mps = g_mps[ep_index((uint8_t)((ep & 0x0F) | (in ? 0x80 : 0)))];
    if (mps == 0) mps = 64;

    if (in) {
        uint32_t want = len > CHUNK ? CHUNK : len;
        if (want == 0) want = mps;
        want = ((want + mps - 1) / mps) * mps;
        if (usb_host_transfer_alloc(want, 0, &u->xfer) != ESP_OK) { u->status = -ENOMEM; urb_send(u); return true; }
        u->xfer->num_bytes = (int)want;
        u->data_off = 0;
        bool real = false;
        xSemaphoreTake(g_mtx, portMAX_DELAY);
        bool is_active = (g_active == s);
        if (is_active)
            for (int i = 0; i < MAX_INFLIGHT; i++) if (!g_inflight[i]) { g_inflight[i] = u; real = true; break; }
        xSemaphoreGive(g_mtx);
        if (real) { cmd_push(C_SUBMIT, u, 0, 0); return true; }
        if (!is_active) { park_in(s, u); return true; }   /* parked PC: answered from the reply cache */
        u->status = -EBUSY;
        urb_send(u);
        return true;
    }

    /* Bulk/interrupt OUT.
     * ESP32-S3 DWC2 freezes on OUT transfers that need more than one DMA descriptor, so every
     * transfer is limited to one max-packet (workaround documented by the reference project).
     * The payload is read from the socket in blocks and submitted packet by packet. */
    if (len == 0) { urb_send(u); return true; }
    if (mps > 512) mps = 512;
    u->sync_mode = true;
    u->sync = xSemaphoreCreateBinary();
    uint8_t *blk = malloc(len > CHUNK ? CHUNK : len);
    if (!u->sync || !blk || usb_host_transfer_alloc(mps, 0, &u->xfer) != ESP_OK) {
        free(blk);
        u->sync_mode = false; u->status = -ENOMEM;
        bool ok = drain(fd, len);
        urb_send(u);
        return ok;
    }
    uint32_t remaining = len, total = 0;
    int32_t status = 0;
    bool conn_ok = true, leaked = false, hw_checked = false;
    while (remaining > 0 && status == 0 && conn_ok) {
        uint32_t n = remaining > CHUNK ? CHUNK : remaining;
        if (!read_full(fd, blk, n)) { conn_ok = false; break; }
        if (!hw_checked) {
            hw_checked = true;
            if (g_active != s) {
                /* Parked PC: answer status polls from the cache, otherwise wait for the printer. */
                uint16_t cmd0 = n >= 4 ? (uint16_t)(blk[0] | (blk[1] << 8)) : 0;
                const rc_t *rc = (n == remaining && is_status_op(cmd0)) ? rc_get(cmd0) : NULL;
                if (rc) { v_set_reply(s, rc); total = n; remaining = 0; break; }
                if (!acquire_hw(s)) { conn_ok = false; break; }
            }
        }
        s->last_out_ms = now_ms();
        if (n > BIG_DATA_BYTES) s->last_data_ms = now_ms();
        capt_feed(s, blk, n);
        uint32_t off = 0;
        while (off < n) {
            uint32_t c = (n - off) > mps ? mps : (n - off);
            memcpy(u->xfer->data_buffer, blk + off, c);
            u->xfer->num_bytes = (int)c;
            cmd_push(C_SUBMIT, u, 0, 0);
            if (xSemaphoreTake(u->sync, pdMS_TO_TICKS(OUT_WAIT_MS)) != pdTRUE) {
                ESP_LOGE(TAG, "bulk OUT timed out; flushing endpoint");
                cmd_push(C_FLUSH_EP, NULL, (ep & 0x0F), 0);
                if (xSemaphoreTake(u->sync, pdMS_TO_TICKS(3000)) != pdTRUE) { leaked = true; conn_ok = false; }
                status = -ETIMEDOUT;
                break;
            }
            if (u->xstatus != USB_TRANSFER_STATUS_COMPLETED) {
                status = map_status((usb_transfer_status_t)u->xstatus);
                break;
            }
            off += c;
            total += c;
        }
        if (status != 0 && conn_ok) {
            if (!drain(fd, remaining - n)) conn_ok = false;
            break;
        }
        remaining -= n;
    }
    free(blk);
    if (leaked) return false; /* transfer still owned by the USB stack: leak it instead of freeing */
    if (!conn_ok) { urb_free(u); return false; }
    u->sync_mode = false;
    u->status = status;
    u->actual = total;
    usb_host_transfer_free(u->xfer);
    u->xfer = NULL;
    urb_send(u);
    return true;
}

static void send_devlist(int fd)
{
    uint8_t hdr[12] = {0};
    put16(hdr, USBIP_VERSION);
    put16(hdr + 2, OP_REP_DEVLIST);
    bool present = g_present;
    put32(hdr + 8, present ? 1 : 0);
    write_full(fd, hdr, sizeof(hdr));
    if (present) {
        xSemaphoreTake(g_mtx, portMAX_DELAY);
        uint8_t blob[312];
        uint8_t ifs[MAX_IFACES * 4];
        int n = g_nif;
        memcpy(blob, g_devblob, sizeof(blob));
        memcpy(ifs, g_ifaceblob, sizeof(ifs));
        xSemaphoreGive(g_mtx);
        write_full(fd, blob, sizeof(blob));
        write_full(fd, ifs, (size_t)n * 4);
    }
}

static void urb_loop(sess_t *s)
{
    int fd = s->fd;
    for (;;) {
        uint8_t h[48];
        if (!read_full(fd, h, sizeof(h))) break;
        uint32_t cmd = get32(h);
        if (cmd == CMD_SUBMIT) {
            if (!handle_submit(s, h)) break;
        } else if (cmd == CMD_UNLINK) {
            urb_t *rr = urb_new(s);
            if (!rr) break;
            rr->seq = get32(h + 4);
            cmd_push(C_UNLINK, rr, get32(h + 20), 0);
        } else {
            ESP_LOGW(TAG, "unknown USB/IP command %lu", (unsigned long)cmd);
            break;
        }
    }
}

static void session_main(sess_t *s)
{
    int fd = s->fd;
    for (;;) {
        uint8_t h[8];
        if (!read_full(fd, h, sizeof(h))) return;
        uint16_t code = (uint16_t)((h[2] << 8) | h[3]);
        if (code == OP_REQ_DEVLIST) {
            send_devlist(fd);
        } else if (code == OP_REQ_IMPORT) {
            char busid[32];
            if (!read_full(fd, busid, sizeof(busid))) return;
            busid[31] = 0;
            uint8_t rep[8] = {0};
            put16(rep, USBIP_VERSION);
            put16(rep + 2, OP_REP_IMPORT);
            if (!g_present || strcmp(busid, BUSID) != 0) {
                put32(rep + 4, 1);
                write_full(fd, rep, sizeof(rep));
                return;
            }
            uint8_t blob[312];
            xSemaphoreTake(g_mtx, portMAX_DELAY);
            memcpy(blob, g_devblob, sizeof(blob));
            xSemaphoreGive(g_mtx);
            if (!write_full(fd, rep, sizeof(rep)) || !write_full(fd, blob, sizeof(blob))) return;
            capt_reset(s);
            s->last_out_ms = s->last_data_ms = now_ms();
            s->imported = true;
            xSemaphoreTake(g_mtx, portMAX_DELAY);
            if (!g_active) g_active = s;
            bool got = (g_active == s);
            xSemaphoreGive(g_mtx);
            log_line("PC .%u attached (%s)", tag(s), got ? "has the printer" : "parked, printer is used by another PC");
            urb_loop(s);
            run_flush();
            s->imported = false;
            xSemaphoreTake(g_mtx, portMAX_DELAY);
            if (g_active == s) g_active = NULL;
            xSemaphoreGive(g_mtx);
            s->gen++;                       /* invalidates everything still in flight for this PC */
            cmd_push_abort(s, false);
            xSemaphoreTake(g_vmtx, portMAX_DELAY);
            for (int i = 0; i < s->nheld; i++) urb_free(s->held_in[i]);
            s->nheld = 0;
            xSemaphoreGive(g_vmtx);
            log_line("PC .%u detached", tag(s));
            return;
        } else {
            return;
        }
    }
}

static void sess_task(void *arg)
{
    sess_t *s = arg;
    session_main(s);
    close(s->fd);
    s->fd = -1;
    s->used = false;
    vTaskDelete(NULL);
}

static void tcp_task(void *arg)
{
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(USBIP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        ESP_LOGE(TAG, "cannot listen on TCP %d", USBIP_PORT);
        vTaskDelete(NULL);
        return;
    }
    g_listen_fd = ls;
    ESP_LOGI(TAG, "USB/IP server listening on TCP %d (up to %d PCs at once)", USBIP_PORT, MAX_SESS);
    for (;;) {
        struct sockaddr_in pa; socklen_t pl = sizeof(pa);
        int fd = accept(ls, (struct sockaddr *)&pa, &pl);
        if (fd < 0) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        sess_t *slot = NULL;
        for (int i = 0; i < MAX_SESS; i++) if (!g_s[i].used) { slot = &g_s[i]; break; }
        if (!slot) { ESP_LOGW(TAG, "too many PCs connected; refusing"); close(fd); continue; }
        int nd = 1, ka = 1, idle = 10, intvl = 5, cnt = 3;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof(ka));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
        uint32_t g = slot->gen + 1;
        memset(slot, 0, sizeof(*slot));
        slot->gen = g;
        slot->fd = fd;
        slot->ip = (uint32_t)pa.sin_addr.s_addr;
        slot->used = true;
        if (xTaskCreate(sess_task, "usbip_sess", 6144, slot, 5, NULL) != pdPASS) { slot->used = false; slot->fd = -1; close(fd); }
    }
}

bool usbip_printer_present(void) { return g_present; }

static void ip_str(uint32_t ip, char *b)
{
    snprintf(b, 16, "%u.%u.%u.%u", (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF), (unsigned)((ip >> 16) & 0xFF), (unsigned)(ip >> 24));
}

size_t usbip_state_json(char *out, size_t cap, uint32_t you)
{
    char yo[16], ob[16] = "", ci[16];
    uint32_t now = now_ms();
    sess_t *a = g_active;
    if (a && a->imported) ip_str(a->ip, ob);
    ip_str(you, yo);
    int n = snprintf(out, cap, "{\"present\":%s,\"owner\":\"%s\",\"you\":\"%s\",\"job\":%s,\"clients\":[",
                     g_present ? "true" : "false", ob, yo, (a && a->imported && a->job_active) ? "true" : "false");
    if (n < 0 || (size_t)n >= cap) return 0;
    bool first = true;
    for (int i = 0; i < MAX_SESS; i++) {
        if (!g_s[i].used || !g_s[i].imported) continue;
        ip_str(g_s[i].ip, ci);
        int m = snprintf(out + n, cap - (size_t)n, "%s\"%s\"", first ? "" : ",", ci);
        if (m < 0 || (size_t)(n + m) >= cap) return 0;
        n += m; first = false;
    }
    int m = snprintf(out + n, cap - (size_t)n, "],\"queue\":[");
    if (m < 0 || (size_t)(n + m) >= cap) return 0;
    n += m; first = true;
    for (int i = 0; i < MAX_SESS; i++) {
        if (!g_s[i].used || !g_s[i].waiting) continue;
        ip_str(g_s[i].ip, ci);
        m = snprintf(out + n, cap - (size_t)n, "%s{\"ip\":\"%s\",\"wait_s\":%lu}", first ? "" : ",", ci,
                     (unsigned long)((now - g_s[i].wait_since) / 1000));
        if (m < 0 || (size_t)(n + m) >= cap) return 0;
        n += m; first = false;
    }
    if ((size_t)n + 3 >= cap) return 0;
    out[n++] = ']'; out[n++] = '}'; out[n] = 0;
    return (size_t)n;
}

size_t usbip_dump_log(char *out, size_t cap)
{
    if (!cap) return 0;
    sess_t *ac = g_active;
    int nclients = 0;
    for (int i = 0; i < MAX_SESS; i++) if (g_s[i].used && g_s[i].imported) nclients++;
    size_t n = (size_t)snprintf(out, cap, "present=%d clients=%d active=.%u job_active=%d parser_ok=%d status_polls=%lu\n---\n",
                                g_present, nclients, tag(ac), ac ? ac->job_active : 0, ac ? ac->cp.ok : 1, (unsigned long)g_polls);
    if (n >= cap) return cap - 1;
    if (g_logmtx) {
        xSemaphoreTake(g_logmtx, portMAX_DELAY);
        size_t c = g_log_len < cap - 1 - n ? g_log_len : cap - 1 - n;
        memcpy(out + n, g_log + (g_log_len - c), c);
        n += c;
        xSemaphoreGive(g_logmtx);
    }
    out[n] = 0;
    return n;
}
bool usbip_client_attached(void)
{
    for (int i = 0; i < MAX_SESS; i++) if (g_s[i].used && g_s[i].imported) return true;
    return false;
}

void usbip_start(void)
{
    g_mtx = xSemaphoreCreateMutex();
    g_logmtx = xSemaphoreCreateMutex();
    g_vmtx = xSemaphoreCreateMutex();
    cmd_q = xQueueCreate(32, sizeof(cmd_t));
    tx_q = xQueueCreate(32, sizeof(urb_t *));
    ev_q = xQueueCreate(8, sizeof(ev_t));
    configASSERT(g_mtx && cmd_q && tx_q && ev_q);

    const usb_host_config_t host_config = { .intr_flags = ESP_INTR_FLAG_LEVEL1 };
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    xTaskCreate(lib_task, "usbip_lib", 6144, NULL, 5, NULL);
    xTaskCreate(client_task, "usbip_cli", 6144, NULL, 6, NULL);
    xTaskCreate(tx_task, "usbip_tx", 4096, NULL, 5, NULL);
    xTaskCreate(tcp_task, "usbip_tcp", 6144, NULL, 5, NULL);
}
