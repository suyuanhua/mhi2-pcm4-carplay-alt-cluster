/* libgal_wifi_shim.so — LD_PRELOAD virtual QNX libusbdi AOA2 device for wireless GAL.
 *
 * Only injected into stock /mnt/app/eso/bin/apps/gal by libsi_adapter.so when a
 * wireless Android Auto session is admitted. Wired USB Android Auto never loads
 * this library and runs 100% stock.
 *
 * Presents a single virtual Android Open Accessory 2.0 device (0x18D1:0x2D01)
 * on the first usbd_connect() handle and bridges its Bulk IN (0x81) and Bulk OUT
 * (0x02) URBs directly to wireless-daemon's stream socket (default
 * /ramdisk/var/run/pcm4-wireless/aa-stream.sock, which relays TCP 5277).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <sys/usbdi.h>
#else
/* Host test definitions matching QNX 6.5 <sys/usbdi.h> layout exactly. */
#define URB_DIR_IN            0x00000001u
#define URB_DIR_OUT           0x00000002u
#define URB_SHORT_XFER_OK     0x00000004u
#define USBD_STATUS_INPROG    0x00000000u
#define USBD_STATUS_CMP       0x01000000u
#define USBD_STATUS_CMP_ERR   0x02000000u
#define USBD_STATUS_ABORTED   0x08000000u
#define USB_DESC_DEVICE       0x01u
#define USB_DESC_CONFIGURATION 0x02u
#define USB_DESC_INTERFACE    0x04u
#define USB_DESC_ENDPOINT     0x05u

struct usbd_connection;
struct usbd_desc_node;
struct usbd_device;
struct usbd_pipe;
struct usbd_urb;

typedef struct usbd_device_descriptor {
    uint8_t  bLength, bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
    uint16_t idVendor, idProduct, bcdDevice;
    uint8_t  iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
} usbd_device_descriptor_t;

typedef struct usbd_configuration_descriptor {
    uint8_t  bLength, bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces, bConfigurationValue, iConfiguration, bmAttributes, MaxPower;
} usbd_configuration_descriptor_t;

typedef struct usbd_interface_descriptor {
    uint8_t  bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting;
    uint8_t  bNumEndpoints, bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface;
} usbd_interface_descriptor_t;

typedef struct usbd_endpoint_descriptor {
    uint8_t  bLength, bDescriptorType, bEndpointAddress, bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} usbd_endpoint_descriptor_t;

typedef union usbd_descriptors {
    struct { uint8_t bLength, bDescriptorType; } generic;
    usbd_device_descriptor_t        device;
    usbd_configuration_descriptor_t configuration;
    usbd_interface_descriptor_t     interface;
    usbd_endpoint_descriptor_t      endpoint;
} usbd_descriptors_t;

typedef struct usbd_device_ident {
    uint32_t vendor, device, dclass, subclass, protocol;
} usbd_device_ident_t;

typedef struct usbd_device_instance {
    uint8_t  path, devno;
    uint16_t generation;
    usbd_device_ident_t ident;
    uint32_t config, iface, alternate;
} usbd_device_instance_t;

typedef struct usbd_funcs {
    uint32_t nentries;
    void (*insertion)(struct usbd_connection *, usbd_device_instance_t *);
    void (*removal)(struct usbd_connection *, usbd_device_instance_t *);
    void (*event)(struct usbd_connection *, usbd_device_instance_t *, uint16_t);
} usbd_funcs_t;

typedef struct usbd_port_attachment {
    uint8_t upstream_devno, upstream_port, upstream_port_speed, upstream_hc;
    uint8_t _reserved[4];
} usbd_port_attachment_t;

typedef struct usbd_bus_topology {
    usbd_port_attachment_t ports[64];
} usbd_bus_topology_t;

typedef struct usbd_connect_parm {
    const char          *path;
    uint16_t             vusb, vusbd;
    uint32_t             flags;
    int32_t              argc;
    char               **argv;
    uint32_t             evtbufsz;
    usbd_device_ident_t *ident;
    usbd_funcs_t        *funcs;
    uint16_t             connect_wait;
    uint8_t              evtprio;
    uint8_t              _reserved[13];
} usbd_connect_parm_t;
#endif

#ifndef USB_DESC_DEVICE
#define USB_DESC_DEVICE        0x01u
#define USB_DESC_CONFIGURATION 0x02u
#define USB_DESC_INTERFACE     0x04u
#define USB_DESC_ENDPOINT      0x05u
#endif

#define SHIM_EXPORT __attribute__((visibility("default")))
#define AOA_VID 0x18D1u
#define AOA_PID 0x2D01u
#define EP_IN_ADDR  0x81u
#define EP_OUT_ADDR 0x02u
#define EP_MAX_PKT  512u
#define VIRT_DEVNO  1u
#define MAX_PENDING_URBS 64

typedef void (*urb_cb_t)(struct usbd_urb *, struct usbd_pipe *, void *);

struct usbd_urb {
    int       is_vendor;
    uint32_t  flags;
    void     *addr;
    uint32_t  len;
    uint32_t  status;
    uint32_t  actual_len;
    urb_cb_t  cb;
    void     *handle;
    struct usbd_pipe *pipe;
    struct usbd_urb  *link;
    struct usbd_urb  *next;
};

struct usbd_pipe {
    uint8_t  ep_addr;
    int      aborted;
    int      closed;
};

struct usbd_device {
    int       attached;
    size_t    extra_size;
    uint8_t   extra[];
};

struct usbd_connection {
    int          primary;
    int          closing;
    int          inserted;
    usbd_funcs_t funcs;
    char         path[128];
    pthread_t    main_tid;
    pthread_t    rx_tid;
    pthread_t    tx_tid;
    int          threads_started;
};

struct urb_queue {
    struct usbd_urb *head;
    struct usbd_urb *tail;
    int count;
    int aborted;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rx_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_tx_cond = PTHREAD_COND_INITIALIZER;
static int g_conn_count = 0;
static int g_sock_fd = -1;
static int g_wake_fds[2] = { -1, -1 };
static int g_stopping = 0;
static struct urb_queue g_rx_q;
static struct urb_queue g_tx_q;
static unsigned long g_rx_bytes = 0, g_tx_bytes = 0;
static unsigned long g_rx_urbs = 0, g_tx_urbs = 0;
static struct usbd_connection *g_primary = NULL;

static usbd_device_instance_t g_virt_inst = {
    .path = 0,
    .devno = VIRT_DEVNO,
    .generation = 1,
    .ident = {
        .vendor = AOA_VID,
        .device = AOA_PID,
        .dclass = 0xFFu,
        .subclass = 0xFFu,
        .protocol = 0x00u,
    },
    .config = 1,
    .iface = 0,
    .alternate = 0,
};

static usbd_descriptors_t g_desc_device = {
    .device = {
        .bLength = 18, .bDescriptorType = USB_DESC_DEVICE,
        .bcdUSB = 0x0200,
        .bDeviceClass = 0x00, .bDeviceSubClass = 0x00, .bDeviceProtocol = 0x00,
        .bMaxPacketSize0 = 64,
        .idVendor = AOA_VID, .idProduct = AOA_PID, .bcdDevice = 0x0100,
        .iManufacturer = 1, .iProduct = 2, .iSerialNumber = 3,
        .bNumConfigurations = 1,
    }
};

static usbd_descriptors_t g_desc_config = {
    .configuration = {
        .bLength = 9, .bDescriptorType = USB_DESC_CONFIGURATION,
        .wTotalLength = 32,
        .bNumInterfaces = 1, .bConfigurationValue = 1,
        .iConfiguration = 0, .bmAttributes = 0xC0, .MaxPower = 50,
    }
};

static usbd_descriptors_t g_desc_iface = {
    .interface = {
        .bLength = 9, .bDescriptorType = USB_DESC_INTERFACE,
        .bInterfaceNumber = 0, .bAlternateSetting = 0,
        .bNumEndpoints = 2,
        .bInterfaceClass = 0xFF, .bInterfaceSubClass = 0xFF, .bInterfaceProtocol = 0x00,
        .iInterface = 0,
    }
};

static usbd_descriptors_t g_desc_ep_in = {
    .endpoint = {
        .bLength = 7, .bDescriptorType = USB_DESC_ENDPOINT,
        .bEndpointAddress = EP_IN_ADDR,
        .bmAttributes = 0x02, /* BULK */
        .wMaxPacketSize = EP_MAX_PKT,
        .bInterval = 0,
    }
};

static usbd_descriptors_t g_desc_ep_out = {
    .endpoint = {
        .bLength = 7, .bDescriptorType = USB_DESC_ENDPOINT,
        .bEndpointAddress = EP_OUT_ADDR,
        .bmAttributes = 0x02, /* BULK */
        .wMaxPacketSize = EP_MAX_PKT,
        .bInterval = 0,
    }
};

static void shim_log(const char *fmt, ...) {
    const char *log_path = getenv("GAL_WIFI_SHIM_LOG");
    if (!log_path || !log_path[0]) log_path = "/tmp/gal_wifi_shim.log";
    FILE *fp = fopen(log_path, "a");
    if (!fp) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        fprintf(fp, "[%5lu.%03lu] [gal-shim] ",
                (unsigned long)ts.tv_sec, (unsigned long)(ts.tv_nsec / 1000000L));
    } else {
        fprintf(fp, "[gal-shim] ");
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fputc('\n', fp);
    fclose(fp);
}

static void wake_rx(void) {
    if (g_wake_fds[1] >= 0) {
        char b = 1;
        ssize_t r = write(g_wake_fds[1], &b, 1);
        (void)r;
    }
}

static void q_push(struct urb_queue *q, struct usbd_urb *u) {
    u->next = NULL;
    if (q->tail) q->tail->next = u;
    else q->head = u;
    q->tail = u;
    q->count++;
}

static struct usbd_urb *q_pop(struct urb_queue *q) {
    struct usbd_urb *u = q->head;
    if (!u) return NULL;
    q->head = u->next;
    if (!q->head) q->tail = NULL;
    u->next = NULL;
    q->count--;
    return u;
}

static void complete_urb(struct usbd_urb *u, uint32_t status, uint32_t actual) {
    urb_cb_t cb = u->cb;
    struct usbd_pipe *pipe = u->pipe;
    void *handle = u->handle;
    u->status = status;
    u->actual_len = actual;
    if (cb) cb(u, pipe, handle);
}

static void drain_queue_err(struct urb_queue *q, uint32_t status) {
    for (;;) {
        pthread_mutex_lock(&g_lock);
        struct usbd_urb *u = q_pop(q);
        pthread_mutex_unlock(&g_lock);
        if (!u) break;
        complete_urb(u, status, 0);
    }
}

static int connect_stream_socket(void) {
    const char *path = getenv("AA_STREAM_SOCKET");
    if (!path || !path[0]) path = "/ramdisk/var/run/pcm4-wireless/aa-stream.sock";
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return -1;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void *rx_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_stopping && !g_rx_q.aborted && g_rx_q.head == NULL) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 250000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            int wrc = pthread_cond_timedwait(&g_rx_cond, &g_lock, &ts);
            if (wrc == ETIMEDOUT && g_sock_fd >= 0 && g_rx_q.head == NULL && !g_stopping) {
                char peek = 0;
                int pfd_val = g_sock_fd;
                pthread_mutex_unlock(&g_lock);
                ssize_t pn = recv(pfd_val, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                int pe = errno;
                pthread_mutex_lock(&g_lock);
                if (pn == 0 || (pn < 0 && pe != EAGAIN && pe != EWOULDBLOCK && pe != EINTR)) {
                    shim_log("rx idle EOF/err (pn=%ld errno=%d)", (long)pn, pe);
                    g_stopping = 1;
                    pthread_cond_broadcast(&g_tx_cond);
                    break;
                }
            }
        }
        if (g_stopping) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        if (g_rx_q.aborted) {
            struct usbd_urb *u = q_pop(&g_rx_q);
            pthread_mutex_unlock(&g_lock);
            if (u) complete_urb(u, USBD_STATUS_ABORTED, 0);
            else {
                pthread_mutex_lock(&g_lock);
                g_rx_q.aborted = 0;
                pthread_mutex_unlock(&g_lock);
            }
            continue;
        }
        struct usbd_urb *u = q_pop(&g_rx_q);
        int fd = g_sock_fd;
        int wfd = g_wake_fds[0];
        pthread_mutex_unlock(&g_lock);
        if (!u) continue;
        if (fd < 0 || !u->addr || u->len == 0) {
            complete_urb(u, fd < 0 ? USBD_STATUS_CMP_ERR : USBD_STATUS_CMP, 0);
            continue;
        }

        struct pollfd pfds[2];
        pfds[0].fd = fd;  pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = wfd; pfds[1].events = POLLIN; pfds[1].revents = 0;
        int rc = poll(pfds, wfd >= 0 ? 2 : 1, -1);
        if (rc < 0) {
            if (errno == EINTR) {
                pthread_mutex_lock(&g_lock);
                /* Put back at head? Simple re-queue at tail preserves order when single-reader */
                q_push(&g_rx_q, u);
                pthread_mutex_unlock(&g_lock);
                continue;
            }
            shim_log("rx poll error errno=%d", errno);
            complete_urb(u, USBD_STATUS_CMP_ERR, 0);
            break;
        }
        if (wfd >= 0 && (pfds[1].revents & POLLIN)) {
            char drain[16];
            ssize_t r = read(wfd, drain, sizeof(drain));
            (void)r;
            pthread_mutex_lock(&g_lock);
            int stop_now = g_stopping || g_rx_q.aborted;
            pthread_mutex_unlock(&g_lock);
            if (stop_now) {
                complete_urb(u, USBD_STATUS_ABORTED, 0);
                if (g_stopping) break;
                continue;
            }
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv(fd, u->addr, u->len, 0);
            if (n > 0) {
                pthread_mutex_lock(&g_lock);
                g_rx_bytes += (unsigned long)n;
                g_rx_urbs++;
                unsigned long cnt = g_rx_urbs, tot = g_rx_bytes;
                pthread_mutex_unlock(&g_lock);
                if (cnt == 1 || (cnt % 500) == 0) {
                    shim_log("rx urbs=%lu bytes=%lu last=%ld", cnt, tot, (long)n);
                }
                complete_urb(u, USBD_STATUS_CMP, (uint32_t)n);
            } else if (n == 0) {
                shim_log("rx stream EOF (total rx=%lu bytes)", g_rx_bytes);
                pthread_mutex_lock(&g_lock);
                g_stopping = 1;
                pthread_cond_broadcast(&g_tx_cond);
                pthread_mutex_unlock(&g_lock);
                complete_urb(u, USBD_STATUS_CMP_ERR, 0);
                break;
            } else {
                if (errno == EINTR || errno == EAGAIN) {
                    pthread_mutex_lock(&g_lock);
                    q_push(&g_rx_q, u);
                    pthread_mutex_unlock(&g_lock);
                    continue;
                }
                shim_log("rx recv error errno=%d", errno);
                pthread_mutex_lock(&g_lock);
                g_stopping = 1;
                pthread_cond_broadcast(&g_tx_cond);
                pthread_mutex_unlock(&g_lock);
                complete_urb(u, USBD_STATUS_CMP_ERR, 0);
                break;
            }
        } else {
            complete_urb(u, USBD_STATUS_ABORTED, 0);
        }
    }
    drain_queue_err(&g_rx_q, USBD_STATUS_ABORTED);
    return NULL;
}

static void *tx_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_stopping && !g_tx_q.aborted && g_tx_q.head == NULL) {
            pthread_cond_wait(&g_tx_cond, &g_lock);
        }
        if (g_stopping) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        if (g_tx_q.aborted) {
            struct usbd_urb *u = q_pop(&g_tx_q);
            pthread_mutex_unlock(&g_lock);
            if (u) complete_urb(u, USBD_STATUS_ABORTED, 0);
            else {
                pthread_mutex_lock(&g_lock);
                g_tx_q.aborted = 0;
                pthread_mutex_unlock(&g_lock);
            }
            continue;
        }
        struct usbd_urb *u = q_pop(&g_tx_q);
        int fd = g_sock_fd;
        pthread_mutex_unlock(&g_lock);
        if (!u) continue;
        if (fd < 0 || !u->addr) {
            complete_urb(u, fd < 0 ? USBD_STATUS_CMP_ERR : USBD_STATUS_CMP, 0);
            continue;
        }
        const uint8_t *p = (const uint8_t *)u->addr;
        uint32_t left = u->len;
        int failed = 0;
        while (left > 0) {
            ssize_t n = send(fd, p, left,
#ifdef MSG_NOSIGNAL
                             MSG_NOSIGNAL
#else
                             0
#endif
            );
            if (n > 0) {
                p += (size_t)n;
                left -= (uint32_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                shim_log("tx send error errno=%d", errno);
                failed = 1;
                break;
            }
        }
        if (failed) {
            pthread_mutex_lock(&g_lock);
            g_stopping = 1;
            wake_rx();
            pthread_mutex_unlock(&g_lock);
            complete_urb(u, USBD_STATUS_CMP_ERR, u->len - left);
            break;
        }
        pthread_mutex_lock(&g_lock);
        g_tx_bytes += (unsigned long)u->len;
        g_tx_urbs++;
        unsigned long cnt = g_tx_urbs, tot = g_tx_bytes;
        pthread_mutex_unlock(&g_lock);
        if (cnt == 1 || (cnt % 500) == 0) {
            shim_log("tx urbs=%lu bytes=%lu last=%u", cnt, tot, (unsigned)u->len);
        }
        complete_urb(u, USBD_STATUS_CMP, u->len);
    }
    drain_queue_err(&g_tx_q, USBD_STATUS_ABORTED);
    return NULL;
}

static void *conn_thread(void *arg) {
    struct usbd_connection *c = (struct usbd_connection *)arg;
    /* Let gal finish storing *connection after usbd_connect() returns. */
    usleep(50000);

    int fd = -1;
    for (int attempt = 0; attempt < 200; ++attempt) {
        pthread_mutex_lock(&g_lock);
        int closing = c->closing;
        pthread_mutex_unlock(&g_lock);
        if (closing) return NULL;
        fd = connect_stream_socket();
        if (fd >= 0) break;
        if (attempt == 0 || (attempt % 20) == 0) {
            shim_log("waiting for aa-stream.sock (attempt=%d)", attempt);
        }
        usleep(100000);
    }
    if (fd < 0) {
        shim_log("failed to connect aa-stream.sock after timeout");
        return NULL;
    }

    pthread_mutex_lock(&g_lock);
    if (c->closing) {
        pthread_mutex_unlock(&g_lock);
        close(fd);
        return NULL;
    }
    g_sock_fd = fd;
    g_stopping = 0;
    memset(&g_rx_q, 0, sizeof(g_rx_q));
    memset(&g_tx_q, 0, sizeof(g_tx_q));
    if (pipe(g_wake_fds) == 0) {
        fcntl(g_wake_fds[0], F_SETFL, O_NONBLOCK);
        fcntl(g_wake_fds[1], F_SETFL, O_NONBLOCK);
    }
    pthread_create(&c->rx_tid, NULL, rx_thread, c);
    pthread_create(&c->tx_tid, NULL, tx_thread, c);
    c->threads_started = 1;
    c->inserted = 1;
    void (*ins_cb)(struct usbd_connection *, usbd_device_instance_t *) = c->funcs.insertion;
    void (*rem_cb)(struct usbd_connection *, usbd_device_instance_t *) = c->funcs.removal;
    pthread_mutex_unlock(&g_lock);

    shim_log("aa-stream.sock connected -> firing virtual AOA insertion (18D1:2D01)");
    if (ins_cb) ins_cb(c, &g_virt_inst);

    /* Wait until RX/TX threads exit on EOF or disconnect. */
    pthread_join(c->rx_tid, NULL);
    pthread_join(c->tx_tid, NULL);

    pthread_mutex_lock(&g_lock);
    int was_inserted = c->inserted;
    int closing = c->closing;
    c->inserted = 0;
    if (g_sock_fd >= 0) { close(g_sock_fd); g_sock_fd = -1; }
    if (g_wake_fds[0] >= 0) { close(g_wake_fds[0]); g_wake_fds[0] = -1; }
    if (g_wake_fds[1] >= 0) { close(g_wake_fds[1]); g_wake_fds[1] = -1; }
    pthread_mutex_unlock(&g_lock);

    if (was_inserted && !closing && rem_cb) {
        shim_log("stream ended -> firing virtual AOA removal");
        rem_cb(c, &g_virt_inst);
    }
    return NULL;
}

/* ==================== QNX libusbdi interposers ==================== */

SHIM_EXPORT int usbd_connect(usbd_connect_parm_t *parm, struct usbd_connection **connection) {
    if (!connection) return EINVAL;
    struct usbd_connection *c = (struct usbd_connection *)calloc(1, sizeof(*c));
    if (!c) return ENOMEM;
    if (parm && parm->path) {
        strncpy(c->path, parm->path, sizeof(c->path) - 1);
    }
    if (parm && parm->funcs) {
        c->funcs = *parm->funcs;
    }

    pthread_mutex_lock(&g_lock);
    int is_primary = (g_conn_count == 0);
    g_conn_count++;
    c->primary = is_primary;
    if (is_primary) g_primary = c;
    pthread_mutex_unlock(&g_lock);

    *connection = c;
    shim_log("usbd_connect path='%s' primary=%d", c->path, is_primary);
    if (is_primary) {
        pthread_create(&c->main_tid, NULL, conn_thread, c);
    }
    return 0;
}

SHIM_EXPORT int usbd_disconnect(struct usbd_connection *connection) {
    if (!connection) return EINVAL;
    pthread_mutex_lock(&g_lock);
    connection->closing = 1;
    int primary = connection->primary;
    if (primary) {
        g_stopping = 1;
        pthread_cond_broadcast(&g_rx_cond);
        pthread_cond_broadcast(&g_tx_cond);
        wake_rx();
        if (g_primary == connection) g_primary = NULL;
    }
    pthread_mutex_unlock(&g_lock);

    shim_log("usbd_disconnect path='%s' primary=%d", connection->path, primary);
    if (primary && connection->main_tid) {
        pthread_join(connection->main_tid, NULL);
    }
    free(connection);
    return 0;
}

SHIM_EXPORT int usbd_topology_ext(struct usbd_connection *connection, uint8_t busno, usbd_bus_topology_t *tp) {
    (void)connection;
    if (!tp) return EINVAL;
    memset(tp, 0xFF, sizeof(*tp));
    if (busno == 0) {
        tp->ports[VIRT_DEVNO].upstream_devno = 0;
        tp->ports[VIRT_DEVNO].upstream_port = 1;
        tp->ports[VIRT_DEVNO].upstream_port_speed = 2; /* USB high speed */
        tp->ports[VIRT_DEVNO].upstream_hc = 0;
    }
    return 0;
}

SHIM_EXPORT int usbd_attach(struct usbd_connection *connection, usbd_device_instance_t *instance,
                            size_t extra, struct usbd_device **device) {
    (void)connection; (void)instance;
    if (!device) return EINVAL;
    struct usbd_device *d = (struct usbd_device *)calloc(1, sizeof(*d) + extra);
    if (!d) return ENOMEM;
    d->attached = 1;
    d->extra_size = extra;
    *device = d;
    shim_log("usbd_attach devno=%u extra=%zu", instance ? instance->devno : 0, extra);
    return 0;
}

SHIM_EXPORT int usbd_detach(struct usbd_device *device) {
    if (!device) return EINVAL;
    shim_log("usbd_detach");
    device->attached = 0;
    free(device);
    return 0;
}

SHIM_EXPORT usbd_descriptors_t *usbd_parse_descriptors(struct usbd_device *device,
                                                       struct usbd_desc_node *root,
                                                       uint8_t type, int index,
                                                       struct usbd_desc_node **node) {
    (void)device; (void)root;
    if (node) *node = NULL;
    switch (type) {
    case USB_DESC_DEVICE:
        return index == 0 ? &g_desc_device : NULL;
    case USB_DESC_CONFIGURATION:
        return index == 0 ? &g_desc_config : NULL;
    case USB_DESC_INTERFACE:
        return index == 0 ? &g_desc_iface : NULL;
    case USB_DESC_ENDPOINT:
        if (index == 0) return &g_desc_ep_in;
        if (index == 1) return &g_desc_ep_out;
        return NULL;
    default:
        return NULL;
    }
}

SHIM_EXPORT char *usbd_string(struct usbd_device *device, uint8_t index, int langid) {
    (void)device; (void)langid;
    switch (index) {
    case 1: return "Google";
    case 2: return "Android Auto";
    case 3: return "WIRELESSAA01";
    default: return NULL;
    }
}

SHIM_EXPORT int usbd_open_pipe(struct usbd_device *device, usbd_descriptors_t *desc,
                               struct usbd_pipe **pipe_out) {
    (void)device;
    if (!desc || !pipe_out) return EINVAL;
    struct usbd_pipe *p = (struct usbd_pipe *)calloc(1, sizeof(*p));
    if (!p) return ENOMEM;
    p->ep_addr = desc->endpoint.bEndpointAddress;
    *pipe_out = p;
    shim_log("usbd_open_pipe ep=0x%02x", (unsigned)p->ep_addr);
    return 0;
}

SHIM_EXPORT int usbd_close_pipe(struct usbd_pipe *pipe) {
    if (!pipe) return EINVAL;
    pipe->closed = 1;
    shim_log("usbd_close_pipe ep=0x%02x", (unsigned)pipe->ep_addr);
    free(pipe);
    return 0;
}

SHIM_EXPORT int usbd_reset_pipe(struct usbd_pipe *pipe) {
    (void)pipe;
    return 0;
}

SHIM_EXPORT int usbd_abort_pipe(struct usbd_pipe *pipe) {
    if (!pipe) return EINVAL;
    pthread_mutex_lock(&g_lock);
    if (pipe->ep_addr & 0x80u) {
        g_rx_q.aborted = 1;
        pthread_cond_broadcast(&g_rx_cond);
        wake_rx();
    } else {
        g_tx_q.aborted = 1;
        pthread_cond_broadcast(&g_tx_cond);
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

SHIM_EXPORT void *usbd_alloc(size_t size) {
    return malloc(size ? size : 1);
}

SHIM_EXPORT void usbd_free(void *ptr) {
    free(ptr);
}

SHIM_EXPORT struct usbd_urb *usbd_alloc_urb(struct usbd_urb *link) {
    struct usbd_urb *u = (struct usbd_urb *)calloc(1, sizeof(*u));
    if (u) u->link = link;
    return u;
}

SHIM_EXPORT struct usbd_urb *usbd_free_urb(struct usbd_urb *urb) {
    if (!urb) return NULL;
    struct usbd_urb *link = urb->link;
    free(urb);
    return link;
}

SHIM_EXPORT int usbd_setup_bulk(struct usbd_urb *urb, uint32_t flags, void *addr, uint32_t len) {
    if (!urb) return EINVAL;
    urb->is_vendor = 0;
    urb->flags = flags;
    urb->addr = addr;
    urb->len = len;
    urb->status = USBD_STATUS_INPROG;
    urb->actual_len = 0;
    return 0;
}

SHIM_EXPORT int usbd_setup_vendor(struct usbd_urb *urb, uint32_t flags, uint16_t request,
                                  uint16_t rtype, uint16_t value, uint16_t index,
                                  void *addr, uint32_t len) {
    (void)request; (void)rtype; (void)value; (void)index;
    if (!urb) return EINVAL;
    urb->is_vendor = 1;
    urb->flags = flags;
    urb->addr = addr;
    urb->len = len;
    urb->status = USBD_STATUS_INPROG;
    urb->actual_len = 0;
    return 0;
}

SHIM_EXPORT int usbd_io(struct usbd_urb *urb, struct usbd_pipe *pipe,
                        void (*func)(struct usbd_urb *, struct usbd_pipe *, void *),
                        void *handle, uint32_t timeout) {
    (void)timeout;
    if (!urb || !pipe) return EINVAL;
    urb->cb = func;
    urb->handle = handle;
    urb->pipe = pipe;
    urb->status = USBD_STATUS_INPROG;
    urb->actual_len = 0;
    if (urb->is_vendor) {
        complete_urb(urb, USBD_STATUS_CMP, 0);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    if (g_stopping || g_sock_fd < 0) {
        pthread_mutex_unlock(&g_lock);
        return ENODEV;
    }
    if (pipe->ep_addr & 0x80u) {
        q_push(&g_rx_q, urb);
        pthread_cond_signal(&g_rx_cond);
    } else {
        q_push(&g_tx_q, urb);
        pthread_cond_signal(&g_tx_cond);
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

SHIM_EXPORT int usbd_urb_status(struct usbd_urb *urb, uint32_t *status, uint32_t *length) {
    if (!urb) return EINVAL;
    if (status) *status = urb->status;
    if (length) *length = urb->actual_len;
    return 0;
}
