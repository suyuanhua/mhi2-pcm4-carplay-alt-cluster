/* Host unit test for libgal_wifi_shim.c: verifies AOA2 descriptors, topology,
 * async Bulk IN/OUT relay over aa-stream.sock, and EOF removal callback. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define USBD_STATUS_CMP 0x01000000u
#define URB_DIR_IN      1u
#define URB_DIR_OUT     2u
#define URB_SHORT_XFER_OK 4u

struct usbd_connection;
struct usbd_desc_node;
struct usbd_device;
struct usbd_pipe;
struct usbd_urb;

typedef struct usbd_device_ident { uint32_t vendor, device, dclass, subclass, protocol; } usbd_device_ident_t;
typedef struct usbd_device_instance {
    uint8_t path, devno; uint16_t generation;
    usbd_device_ident_t ident; uint32_t config, iface, alternate;
} usbd_device_instance_t;
typedef struct usbd_funcs {
    uint32_t nentries;
    void (*insertion)(struct usbd_connection *, usbd_device_instance_t *);
    void (*removal)(struct usbd_connection *, usbd_device_instance_t *);
    void (*event)(struct usbd_connection *, usbd_device_instance_t *, uint16_t);
} usbd_funcs_t;
typedef struct usbd_connect_parm {
    const char *path; uint16_t vusb, vusbd; uint32_t flags; int32_t argc; char **argv;
    uint32_t evtbufsz; usbd_device_ident_t *ident; usbd_funcs_t *funcs;
    uint16_t connect_wait; uint8_t evtprio; uint8_t _reserved[13];
} usbd_connect_parm_t;
typedef struct usbd_port_attachment { uint8_t upstream_devno, upstream_port, upstream_port_speed, upstream_hc, _r[4]; } usbd_port_attachment_t;
typedef struct usbd_bus_topology { usbd_port_attachment_t ports[64]; } usbd_bus_topology_t;

typedef struct { uint8_t bLength, bDescriptorType; uint16_t bcdUSB; uint8_t cls, sub, proto, mps; uint16_t vid, pid, bcdDev; uint8_t iM, iP, iS, nCfg; } dev_desc_t;
typedef union usbd_descriptors { dev_desc_t device; uint8_t raw[18]; } usbd_descriptors_t;

extern int usbd_connect(usbd_connect_parm_t *, struct usbd_connection **);
extern int usbd_disconnect(struct usbd_connection *);
extern int usbd_topology_ext(struct usbd_connection *, uint8_t, usbd_bus_topology_t *);
extern int usbd_attach(struct usbd_connection *, usbd_device_instance_t *, size_t, struct usbd_device **);
extern int usbd_detach(struct usbd_device *);
extern usbd_descriptors_t *usbd_parse_descriptors(struct usbd_device *, struct usbd_desc_node *, uint8_t, int, struct usbd_desc_node **);
extern char *usbd_string(struct usbd_device *, uint8_t, int);
extern int usbd_open_pipe(struct usbd_device *, usbd_descriptors_t *, struct usbd_pipe **);
extern int usbd_close_pipe(struct usbd_pipe *);
extern struct usbd_urb *usbd_alloc_urb(struct usbd_urb *);
extern struct usbd_urb *usbd_free_urb(struct usbd_urb *);
extern int usbd_setup_bulk(struct usbd_urb *, uint32_t, void *, uint32_t);
extern int usbd_io(struct usbd_urb *, struct usbd_pipe *, void (*)(struct usbd_urb *, struct usbd_pipe *, void *), void *, uint32_t);
extern int usbd_urb_status(struct usbd_urb *, uint32_t *, uint32_t *);

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static volatile int g_ins = 0, g_rem = 0, g_rx_done = 0, g_tx_done = 0;
static usbd_device_instance_t g_last_inst;
static uint32_t g_rx_status = 0, g_rx_len = 0, g_tx_status = 0, g_tx_len = 0;

static void on_ins(struct usbd_connection *c, usbd_device_instance_t *inst) {
    (void)c;
    pthread_mutex_lock(&g_m); g_last_inst = *inst; g_ins = 1; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_m);
}
static void on_rem(struct usbd_connection *c, usbd_device_instance_t *inst) {
    (void)c; (void)inst;
    pthread_mutex_lock(&g_m); g_rem = 1; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_m);
}
static void on_rx(struct usbd_urb *u, struct usbd_pipe *p, void *h) {
    (void)p; (void)h;
    uint32_t st = 0, ln = 0; usbd_urb_status(u, &st, &ln);
    pthread_mutex_lock(&g_m); g_rx_status = st; g_rx_len = ln; g_rx_done = 1; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_m);
}
static void on_tx(struct usbd_urb *u, struct usbd_pipe *p, void *h) {
    (void)p; (void)h;
    uint32_t st = 0, ln = 0; usbd_urb_status(u, &st, &ln);
    pthread_mutex_lock(&g_m); g_tx_status = st; g_tx_len = ln; g_tx_done = 1; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_m);
}

static void *mock_server(void *arg) {
    int lfd = *(int *)arg;
    int cfd = accept(lfd, NULL, NULL);
    assert(cfd >= 0);
    const char *msg = "AAP-SERVER-HELLO";
    assert(send(cfd, msg, strlen(msg), 0) == (ssize_t)strlen(msg));
    char buf[64] = {0};
    ssize_t n = recv(cfd, buf, sizeof(buf), 0);
    assert(n == 11 && memcmp(buf, "GAL-TX-TEST", 11) == 0);
    close(cfd);
    return NULL;
}

int main(void) {
    char spath[] = "/tmp/test-aa-shim-XXXXXX";
    int tmpfd = mkstemp(spath); assert(tmpfd >= 0); close(tmpfd); unlink(spath);
    setenv("AA_STREAM_SOCKET", spath, 1);
    setenv("GAL_WIFI_SHIM_LOG", "/tmp/test-gal-shim.log", 1);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0); assert(lfd >= 0);
    struct sockaddr_un a; memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    strncpy(a.sun_path, spath, sizeof(a.sun_path) - 1);
    assert(bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0);
    assert(listen(lfd, 1) == 0);
    pthread_t srv; assert(pthread_create(&srv, NULL, mock_server, &lfd) == 0);

    usbd_funcs_t funcs = { 3, on_ins, on_rem, NULL };
    usbd_connect_parm_t p; memset(&p, 0, sizeof(p)); p.path = "/dev/io-usb/io-usb"; p.funcs = &funcs;
    struct usbd_connection *conn = NULL;
    assert(usbd_connect(&p, &conn) == 0 && conn != NULL);

    pthread_mutex_lock(&g_m);
    while (!g_ins) pthread_cond_wait(&g_cv, &g_m);
    pthread_mutex_unlock(&g_m);
    assert(g_last_inst.ident.vendor == 0x18D1u && g_last_inst.ident.device == 0x2D01u);

    usbd_bus_topology_t tp;
    assert(usbd_topology_ext(conn, 0, &tp) == 0);
    assert(tp.ports[1].upstream_devno == 0 && tp.ports[1].upstream_port_speed == 2);

    struct usbd_device *dev = NULL;
    assert(usbd_attach(conn, &g_last_inst, 32, &dev) == 0 && dev != NULL);
    usbd_descriptors_t *d = usbd_parse_descriptors(dev, NULL, 1, 0, NULL);
    assert(d && d->device.vid == 0x18D1u && d->device.pid == 0x2D01u);
    assert(strcmp(usbd_string(dev, 1, 0), "Google") == 0);
    usbd_descriptors_t *ep_in = usbd_parse_descriptors(dev, NULL, 5, 0, NULL);
    usbd_descriptors_t *ep_out = usbd_parse_descriptors(dev, NULL, 5, 1, NULL);
    assert(ep_in && ep_out && usbd_parse_descriptors(dev, NULL, 5, 2, NULL) == NULL);

    struct usbd_pipe *pin = NULL, *pout = NULL;
    assert(usbd_open_pipe(dev, ep_in, &pin) == 0);
    assert(usbd_open_pipe(dev, ep_out, &pout) == 0);

    struct usbd_urb *urx = usbd_alloc_urb(NULL);
    char rxbuf[64] = {0};
    assert(usbd_setup_bulk(urx, URB_DIR_IN | URB_SHORT_XFER_OK, rxbuf, sizeof(rxbuf)) == 0);
    assert(usbd_io(urx, pin, on_rx, NULL, 0) == 0);
    pthread_mutex_lock(&g_m);
    while (!g_rx_done) pthread_cond_wait(&g_cv, &g_m);
    pthread_mutex_unlock(&g_m);
    assert(g_rx_status == USBD_STATUS_CMP && g_rx_len == 16 && memcmp(rxbuf, "AAP-SERVER-HELLO", 16) == 0);

    struct usbd_urb *utx = usbd_alloc_urb(NULL);
    char txbuf[] = "GAL-TX-TEST";
    assert(usbd_setup_bulk(utx, URB_DIR_OUT | URB_SHORT_XFER_OK, txbuf, 11) == 0);
    assert(usbd_io(utx, pout, on_tx, NULL, 0) == 0);
    pthread_mutex_lock(&g_m);
    while (!g_tx_done) pthread_cond_wait(&g_cv, &g_m);
    pthread_mutex_unlock(&g_m);
    assert(g_tx_status == USBD_STATUS_CMP && g_tx_len == 11);

    pthread_join(srv, NULL);
    pthread_mutex_lock(&g_m);
    while (!g_rem) pthread_cond_wait(&g_cv, &g_m);
    pthread_mutex_unlock(&g_m);

    usbd_free_urb(urx); usbd_free_urb(utx);
    usbd_close_pipe(pin); usbd_close_pipe(pout);
    usbd_detach(dev); usbd_disconnect(conn);
    close(lfd); unlink(spath); unlink("/tmp/test-gal-shim.log");
    printf("PASS: test_gal_wifi_shim (AOA2 descriptors, Bulk IN/OUT relay, EOF removal)\n");
    return 0;
}
