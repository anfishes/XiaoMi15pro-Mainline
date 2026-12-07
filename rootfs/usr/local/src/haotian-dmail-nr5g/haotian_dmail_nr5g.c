/*
 * libhaotian-dmail-nr5g.so — Clean LD_PRELOAD QMI NAS + WMS shim for dmail on 5G SA
 *
 * 1. Subscribes to QMI NAS_CONFIG_SIG_INFO2 (0x006C) NR5G RSRP thresholds/delta
 *    and polls NAS_GET_SIGNAL_INFO (0x004F) on registration so the modem pushes
 *    live 5G NR signal updates (0x0051).
 * 2. When NAS 0x004F / 0x0051 carries NR5G Signal Info (TLV 0x17) without an
 *    LTE Signal Info TLV (0x14), appends a synthetic TLV 0x14 using the real
 *    5G NR RSRP/SNR/RSRQ so dmail's org.dmail.Modem1.Signal reports live 5G
 *    signal strength (0..100%) instead of 0.
 * 3. Converts non-UTF-8 UTF-16LE CJK operator names (e.g. "中国移动") in
 *    NAS_SERVING_SYSTEM (0x0024) TLV 0x12 into valid UTF-8.
 * 4. Transparent 5G SA SMS CSFB fallback: on pure 5G SA without VoNR/IMS,
 *    cs_attach_state is detached (2) and QMI WMS_RAW_SEND (0x0020) returns
 *    QMI error 0x0035 (NETWORK_NOT_READY). On 0x0035, temporarily switches
 *    mode_pref (power-cycle only, non-NV) to 4G LTE+3G+2G until CS attaches,
 *    retries the exact WMS_RAW_SEND, returns the real success response to dmail,
 *    and automatically restores 5G SA (after 15s idle in dmail daemon, or
 *    immediately in short-lived dmailctl CLI).
 *
 * Read-only with respect to modem NV/EFS; never modifies /usr/bin/dmail.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <linux/qrtr.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#ifndef QRTR_PORT_CTRL
#define QRTR_PORT_CTRL 0xfffffffeU
#endif

#define QRTR_TYPE_NEW_SERVER 4U
#define QRTR_TYPE_DEL_SERVER 5U
#define QRTR_TYPE_NEW_LOOKUP 10U
#define QMI_SVC_NAS          3U
#define QMI_SVC_WMS          5U

#define QMI_FLAG_REQ         0x00U
#define QMI_FLAG_RESP        0x02U
#define QMI_FLAG_IND         0x04U

#define QMI_NAS_IND_REG      0x0003U
#define QMI_NAS_SERVING_SYS  0x0024U
#define QMI_NAS_SET_SEL_PREF 0x0033U
#define QMI_NAS_GET_SEL_PREF 0x0034U
#define QMI_NAS_CFG_SIG1     0x004EU
#define QMI_NAS_GET_SIG_INFO 0x004FU
#define QMI_NAS_SIG_INFO_IND 0x0051U
#define QMI_NAS_CFG_SIG2     0x006CU

#define QMI_WMS_RAW_SEND     0x0020U
#define QMI_ERR_NET_NOT_RDY  0x0035U

/* High transaction IDs reserved for internal shim probes (dmail counts up from 1). */
#define TXN_NR5G_CFG         0xFE01U
#define TXN_NR5G_POLL        0xFE02U

/* NR5G + TDSCDMA bits in NAS mode_pref (0x007c -> 0x001c = GSM|WCDMA|LTE). */
#define NAS_MODE_NR5G_MASK   0x0060U
#define NAS_MODE_LTE_FALLBK  0x001CU

typedef ssize_t (*sendto_fn)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
typedef ssize_t (*recvfrom_fn)(int, void *, size_t, int, struct sockaddr *, socklen_t *);

static sendto_fn real_sendto_fn = NULL;
static recvfrom_fn real_recvfrom_fn = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_nas_known = 0;
static uint32_t g_nas_node = 0;
static uint32_t g_nas_port = 0;
static int g_cfg_fd = -1;
static uint32_t g_cfg_port = 0;
static time_t g_last_poll_sec = 0;

static int g_wms_known = 0;
static uint32_t g_wms_node = 0;
static uint32_t g_wms_port = 0;

/* Cached last outgoing WMS_RAW_SEND (0x0020) for transparent 0x0035 retry */
static uint8_t g_last_wms_req[1024];
static size_t g_last_wms_len = 0;
static uint16_t g_last_wms_txn = 0;

/* Auto-CSFB-for-SMS state & delayed 5G restore thread */
static int g_csfb_active = 0;
static int g_restore_thread_running = 0;
static uint16_t g_csfb_orig_mode = 0x007CU;
static time_t g_csfb_restore_at = 0;

static void init_syms(void) {
    if (!real_sendto_fn)
        real_sendto_fn = (sendto_fn)dlsym(RTLD_NEXT, "sendto");
    if (!real_recvfrom_fn)
        real_recvfrom_fn = (recvfrom_fn)dlsym(RTLD_NEXT, "recvfrom");
}

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
    p[2] = (uint8_t)((v >> 16) & 0xffU);
    p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static time_t mono_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return ts.tv_sec;
    return 0;
}

static int is_dmail_daemon(void) {
    return program_invocation_short_name &&
           strcmp(program_invocation_short_name, "dmail") == 0;
}

static int is_nas_addr(const struct sockaddr *sa, socklen_t salen) {
    if (!sa || salen < (socklen_t)sizeof(struct sockaddr_qrtr))
        return 0;
    const struct sockaddr_qrtr *sq = (const struct sockaddr_qrtr *)sa;
    if (sq->sq_family != AF_QIPCRTR)
        return 0;
    pthread_mutex_lock(&g_lock);
    int match = g_nas_known && sq->sq_node == g_nas_node && sq->sq_port == g_nas_port;
    pthread_mutex_unlock(&g_lock);
    return match;
}

static int is_wms_addr(const struct sockaddr *sa, socklen_t salen) {
    if (!sa || salen < (socklen_t)sizeof(struct sockaddr_qrtr))
        return 0;
    const struct sockaddr_qrtr *sq = (const struct sockaddr_qrtr *)sa;
    if (sq->sq_family != AF_QIPCRTR)
        return 0;
    pthread_mutex_lock(&g_lock);
    int match = g_wms_known && sq->sq_node == g_wms_node && sq->sq_port == g_wms_port;
    pthread_mutex_unlock(&g_lock);
    return match;
}

static int parse_qmi_result_err(const uint8_t *p, size_t len, uint16_t *err_out) {
    if (len < 7)
        return 0;
    uint16_t mlen = rd_le16(p + 5);
    size_t end = 7 + (size_t)mlen;
    if (end > len)
        return 0;
    size_t i = 7;
    while (i + 3 <= end) {
        uint8_t t = p[i];
        uint16_t l = rd_le16(p + i + 1);
        if (i + 3 + l > end)
            break;
        if (t == 0x02 && l == 4) {
            uint16_t res = rd_le16(p + i + 3);
            uint16_t err = rd_le16(p + i + 5);
            *err_out = (res == 0) ? 0 : err;
            return 1;
        }
        i += 3 + l;
    }
    return 0;
}

/* Synchronous QRTR service lookup on an isolated socket (needed by dmailctl sms send). */
static int qrtr_lookup_svc(uint32_t target_svc, uint32_t *node_out, uint32_t *port_out) {
    if (!real_sendto_fn || !real_recvfrom_fn)
        return 0;
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_qrtr me;
    socklen_t mlen = sizeof(me);
    memset(&me, 0, sizeof(me));
    if (getsockname(fd, (struct sockaddr *)&me, &mlen) < 0) {
        close(fd);
        return 0;
    }

    struct sockaddr_qrtr ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.sq_family = AF_QIPCRTR;
    ctrl.sq_node = me.sq_node;
    ctrl.sq_port = QRTR_PORT_CTRL;

    uint8_t pkt[20];
    memset(pkt, 0, sizeof(pkt));
    wr_le32(pkt + 0, QRTR_TYPE_NEW_LOOKUP);
    wr_le32(pkt + 4, target_svc);

    if (real_sendto_fn(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        close(fd);
        return 0;
    }

    int found = 0;
    for (int i = 0; i < 32; i++) {
        uint8_t resp[64];
        struct sockaddr_qrtr src;
        socklen_t slen = sizeof(src);
        ssize_t r = real_recvfrom_fn(fd, resp, sizeof(resp), 0, (struct sockaddr *)&src, &slen);
        if (r < 20)
            break;
        uint32_t cmd = rd_le32(resp + 0);
        uint32_t svc = rd_le32(resp + 4);
        uint32_t node = rd_le32(resp + 12);
        uint32_t port = rd_le32(resp + 16);
        if (cmd == QRTR_TYPE_NEW_SERVER) {
            if (svc == 0 && node == 0 && port == 0)
                break;
            if (svc == target_svc) {
                *node_out = node;
                *port_out = port;
                found = 1;
                break;
            }
        }
    }
    close(fd);
    return found;
}

/* Synchronous QMI helper on an isolated AF_QIPCRTR socket (never touches dmail's fd). */
static ssize_t qmi_sync_call(uint32_t node, uint32_t port,
                             const uint8_t *req, size_t req_len,
                             uint8_t *resp, size_t resp_cap, int timeout_ms) {
    if (!real_sendto_fn || !real_recvfrom_fn || req_len < 7)
        return -1;
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_qrtr dst;
    memset(&dst, 0, sizeof(dst));
    dst.sq_family = AF_QIPCRTR;
    dst.sq_node = node;
    dst.sq_port = port;

    uint16_t want_txn = rd_le16(req + 1);
    uint16_t want_mid = rd_le16(req + 3);

    if (real_sendto_fn(fd, req, req_len, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        close(fd);
        return -1;
    }

    for (int tries = 0; tries < 8; tries++) {
        struct sockaddr_qrtr src;
        socklen_t slen = sizeof(src);
        ssize_t r = real_recvfrom_fn(fd, resp, resp_cap, 0, (struct sockaddr *)&src, &slen);
        if (r < 7) {
            close(fd);
            return -1;
        }
        if (resp[0] == QMI_FLAG_RESP &&
            rd_le16(resp + 1) == want_txn &&
            rd_le16(resp + 3) == want_mid) {
            close(fd);
            return r;
        }
    }
    close(fd);
    return -1;
}

static int nas_get_mode_pref(uint32_t node, uint32_t port, uint16_t *mode_out) {
    uint8_t req[7];
    req[0] = QMI_FLAG_REQ;
    wr_le16(req + 1, 1);
    wr_le16(req + 3, QMI_NAS_GET_SEL_PREF);
    wr_le16(req + 5, 0);

    uint8_t resp[512];
    ssize_t r = qmi_sync_call(node, port, req, sizeof(req), resp, sizeof(resp), 2000);
    if (r < 7)
        return 0;
    uint16_t mlen = rd_le16(resp + 5);
    size_t end = 7 + (size_t)mlen;
    if (end > (size_t)r)
        return 0;
    size_t i = 7;
    while (i + 3 <= end) {
        uint8_t t = resp[i];
        uint16_t l = rd_le16(resp + i + 1);
        if (i + 3 + l > end)
            break;
        if (t == 0x11 && l == 2) {
            *mode_out = rd_le16(resp + i + 3);
            return 1;
        }
        i += 3 + l;
    }
    return 0;
}

static int nas_set_mode_pref(uint32_t node, uint32_t port, uint16_t mode_pref) {
    /* QMI NAS_SET_SYSTEM_SELECTION_PREFERENCE (0x0033):
     * TLV 0x17: change_duration = 0 (power-cycle only, does not write NV)
     * TLV 0x11: mode_pref (u16) */
    uint8_t req[16];
    req[0] = QMI_FLAG_REQ;
    wr_le16(req + 1, 1);
    wr_le16(req + 3, QMI_NAS_SET_SEL_PREF);
    wr_le16(req + 5, 9);
    req[7] = 0x17; wr_le16(req + 8, 1); req[10] = 0x00;
    req[11] = 0x11; wr_le16(req + 12, 2); wr_le16(req + 14, mode_pref);

    uint8_t resp[128];
    ssize_t r = qmi_sync_call(node, port, req, sizeof(req), resp, sizeof(resp), 2000);
    uint16_t err = 0xFFFF;
    return r >= 7 && parse_qmi_result_err(resp, (size_t)r, &err) && err == 0;
}

static int nas_is_cs_attached(uint32_t node, uint32_t port) {
    uint8_t req[7];
    req[0] = QMI_FLAG_REQ;
    wr_le16(req + 1, 1);
    wr_le16(req + 3, QMI_NAS_SERVING_SYS);
    wr_le16(req + 5, 0);

    uint8_t resp[512];
    ssize_t r = qmi_sync_call(node, port, req, sizeof(req), resp, sizeof(resp), 2000);
    if (r < 7)
        return 0;
    uint16_t mlen = rd_le16(resp + 5);
    size_t end = 7 + (size_t)mlen;
    if (end > (size_t)r)
        return 0;
    size_t i = 7;
    while (i + 3 <= end) {
        uint8_t t = resp[i];
        uint16_t l = rd_le16(resp + i + 1);
        if (i + 3 + l > end)
            break;
        if (t == 0x01 && l >= 2) {
            /* reg_state == 1 (registered) && cs_attach_state == 1 (attached) */
            return resp[i + 3] == 0x01 && resp[i + 4] == 0x01;
        }
        i += 3 + l;
    }
    return 0;
}

static void *restore_5g_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(1);
        pthread_mutex_lock(&g_lock);
        if (!g_csfb_active) {
            g_restore_thread_running = 0;
            pthread_mutex_unlock(&g_lock);
            return NULL;
        }
        time_t now = mono_sec();
        if (now < g_csfb_restore_at) {
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        int nas_ok = g_nas_known;
        uint32_t node = g_nas_node;
        uint32_t port = g_nas_port;
        uint16_t orig = g_csfb_orig_mode;
        g_csfb_active = 0;
        g_restore_thread_running = 0;
        pthread_mutex_unlock(&g_lock);

        if (nas_ok) {
            fprintf(stderr, "haotian-dmail: SMS complete, restoring 5G mode_pref=0x%04x\n", orig);
            (void)nas_set_mode_pref(node, port, orig);
        }
        return NULL;
    }
}

static ssize_t retry_sms_via_4g_csfb(uint8_t *buf, size_t buf_cap, uint16_t txn) {
    uint8_t req_copy[1024];
    size_t req_len = 0;
    uint32_t nas_node = 0, nas_port = 0, wms_node = 0, wms_port = 0;
    int ready = 0;
    int nas_ok = 0;

    pthread_mutex_lock(&g_lock);
    if (g_wms_known && g_last_wms_len >= 7 && g_last_wms_txn == txn) {
        req_len = g_last_wms_len;
        memcpy(req_copy, g_last_wms_req, req_len);
        nas_ok = g_nas_known;
        nas_node = g_nas_node;
        nas_port = g_nas_port;
        wms_node = g_wms_node;
        wms_port = g_wms_port;
        ready = 1;
    }
    pthread_mutex_unlock(&g_lock);

    if (!ready)
        return -1;

    if (!nas_ok) {
        if (!qrtr_lookup_svc(QMI_SVC_NAS, &nas_node, &nas_port))
            return -1;
        pthread_mutex_lock(&g_lock);
        g_nas_node = nas_node;
        g_nas_port = nas_port;
        g_nas_known = 1;
        pthread_mutex_unlock(&g_lock);
    }

    uint16_t cur_mode = 0;
    int switched_now = 0;
    uint16_t orig_mode_local = 0x007CU;

    if (nas_get_mode_pref(nas_node, nas_port, &cur_mode) && (cur_mode & NAS_MODE_NR5G_MASK)) {
        uint16_t lte_mode = (uint16_t)(cur_mode & ~NAS_MODE_NR5G_MASK);
        if (lte_mode == 0)
            lte_mode = NAS_MODE_LTE_FALLBK;
        fprintf(stderr, "haotian-dmail: SMS 0x0035 on 5G SA, temporary 4G CSFB (0x%04x -> 0x%04x)\n",
                cur_mode, lte_mode);
        pthread_mutex_lock(&g_lock);
        if (!g_csfb_active) {
            g_csfb_orig_mode = cur_mode;
            g_csfb_active = 1;
        }
        orig_mode_local = g_csfb_orig_mode;
        pthread_mutex_unlock(&g_lock);

        if (!nas_set_mode_pref(nas_node, nas_port, lte_mode)) {
            pthread_mutex_lock(&g_lock);
            g_csfb_active = 0;
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        switched_now = 1;
    } else {
        pthread_mutex_lock(&g_lock);
        if (g_csfb_active)
            orig_mode_local = g_csfb_orig_mode;
        pthread_mutex_unlock(&g_lock);
    }

    /* Wait up to 8s for 4G LTE CS attach (typically 1-2s). */
    int cs_ok = 0;
    for (int i = 0; i < 32; i++) {
        if (nas_is_cs_attached(nas_node, nas_port)) {
            cs_ok = 1;
            break;
        }
        usleep(250000);
    }

    ssize_t retry_ret = -1;
    if (cs_ok) {
        uint8_t resp[512];
        ssize_t r = qmi_sync_call(wms_node, wms_port, req_copy, req_len, resp, sizeof(resp), 12000);
        if (r >= 7 && (size_t)r <= buf_cap) {
            memcpy(buf, resp, (size_t)r);
            retry_ret = r;
            uint16_t rerr = 0xFFFF;
            parse_qmi_result_err(resp, (size_t)r, &rerr);
            fprintf(stderr, "haotian-dmail: 4G CSFB SMS retry result=0x%04x\n", rerr);
        }
    } else {
        fprintf(stderr, "haotian-dmail: 4G CSFB wait timed out\n");
    }

    /* Restore 5G SA: delayed 15s in dmail daemon (for multi-part SMS & replies),
     * or immediately in short-lived dmailctl CLI or if CSFB fallback failed. */
    if (retry_ret >= 7 && is_dmail_daemon()) {
        pthread_mutex_lock(&g_lock);
        if (g_csfb_active) {
            g_csfb_restore_at = mono_sec() + 15;
            if (!g_restore_thread_running) {
                pthread_t tid;
                if (pthread_create(&tid, NULL, restore_5g_thread, NULL) == 0) {
                    pthread_detach(tid);
                    g_restore_thread_running = 1;
                }
            }
        }
        pthread_mutex_unlock(&g_lock);
    } else if (switched_now) {
        fprintf(stderr, "haotian-dmail: restoring 5G mode_pref=0x%04x\n", orig_mode_local);
        (void)nas_set_mode_pref(nas_node, nas_port, orig_mode_local);
        pthread_mutex_lock(&g_lock);
        g_csfb_active = 0;
        pthread_mutex_unlock(&g_lock);
    }

    return retry_ret;
}

static void send_nr5g_cfg_and_poll(int fd, const struct sockaddr_qrtr *nas_addr, int send_cfg) {
    if (!real_sendto_fn)
        return;

    if (send_cfg) {
        /*
         * QMI NAS_CONFIG_SIG_INFO2 (0x006C):
         *   TLV 0x24: NR5G RSRP Threshold List: count=5, [-125, -115, -105, -95, -85] dBm
         *   TLV 0x25: NR5G RSRP Delta = 2 dB
         */
        static const uint8_t tlv_payload[] = {
            0x24, 0x0b, 0x00,
            0x05,
            0x83, 0xff, /* -125 */
            0x8d, 0xff, /* -115 */
            0x97, 0xff, /* -105 */
            0xa1, 0xff, /*  -95 */
            0xab, 0xff, /*  -85 */
            0x25, 0x02, 0x00,
            0x02, 0x00  /* 2 dB delta */
        };
        uint8_t msg[7 + sizeof(tlv_payload)];
        msg[0] = QMI_FLAG_REQ;
        wr_le16(msg + 1, TXN_NR5G_CFG);
        wr_le16(msg + 3, QMI_NAS_CFG_SIG2);
        wr_le16(msg + 5, (uint16_t)sizeof(tlv_payload));
        memcpy(msg + 7, tlv_payload, sizeof(tlv_payload));
        (void)real_sendto_fn(fd, msg, sizeof(msg), MSG_DONTWAIT,
                             (const struct sockaddr *)nas_addr, sizeof(*nas_addr));
    }

    /* QMI NAS_GET_SIGNAL_INFO (0x004F) */
    uint8_t poll_msg[7];
    poll_msg[0] = QMI_FLAG_REQ;
    wr_le16(poll_msg + 1, TXN_NR5G_POLL);
    wr_le16(poll_msg + 3, QMI_NAS_GET_SIG_INFO);
    wr_le16(poll_msg + 5, 0);
    (void)real_sendto_fn(fd, poll_msg, sizeof(poll_msg), MSG_DONTWAIT,
                         (const struct sockaddr *)nas_addr, sizeof(*nas_addr));
}

/*
 * Parse NAS 0x004F / 0x0051 TLVs:
 *   TLV 0x14 (LTE):  i8 rssi, i8 rsrq, i16 rsrp, i16 snr (6 bytes)
 *   TLV 0x17 (NR5G): i16 rsrp, i16 snr (4 bytes)
 *   TLV 0x18 (NR5G): i16 rsrq (2 bytes)
 */
static int parse_signal_tlvs(const uint8_t *tlvs, size_t len,
                             int *has_lte, int *has_nr,
                             int16_t *nr_rsrp, int16_t *nr_snr,
                             int *has_nr_rsrq, int16_t *nr_rsrq) {
    *has_lte = 0;
    *has_nr = 0;
    *has_nr_rsrq = 0;
    size_t i = 0;
    while (i + 3 <= len) {
        uint8_t t = tlvs[i];
        uint16_t l = rd_le16(tlvs + i + 1);
        if (i + 3 + l > len)
            break;
        const uint8_t *v = tlvs + i + 3;
        if (t == 0x14 && l >= 6) {
            *has_lte = 1;
        } else if (t == 0x17 && l >= 4) {
            int16_t rsrp = (int16_t)rd_le16(v);
            int16_t snr = (int16_t)rd_le16(v + 2);
            if (rsrp > -150 && rsrp <= -30) {
                *has_nr = 1;
                *nr_rsrp = rsrp;
                *nr_snr = snr;
            }
        } else if (t == 0x18 && l >= 2) {
            int16_t rsrq = (int16_t)rd_le16(v);
            if (rsrq > -50 && rsrq <= 0) {
                *has_nr_rsrq = 1;
                *nr_rsrq = rsrq;
            }
        }
        i += 3 + l;
    }
    return *has_nr;
}

static void build_lte_tlv_from_nr(uint8_t out[9], int16_t nr_rsrp, int16_t nr_snr,
                                  int has_nr_rsrq, int16_t nr_rsrq) {
    int rssi = (int)nr_rsrp + 22;
    if (rssi < -125) rssi = -125;
    if (rssi > -30) rssi = -30;
    int rsrq = has_nr_rsrq ? (int)nr_rsrq : -10;
    if (rsrq < -20) rsrq = -20;
    if (rsrq > -3) rsrq = -3;

    out[0] = 0x14;
    wr_le16(out + 1, 6);
    out[3] = (uint8_t)(int8_t)rssi;
    out[4] = (uint8_t)(int8_t)rsrq;
    wr_le16(out + 5, (uint16_t)nr_rsrp);
    wr_le16(out + 7, (uint16_t)nr_snr);
}

static int is_valid_utf8(const uint8_t *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) {
            if (c == 0)
                return 0;
            i++;
        } else if ((c & 0xe0) == 0xc0) {
            if (i + 1 >= n || (s[i + 1] & 0xc0) != 0x80 || c < 0xc2)
                return 0;
            i += 2;
        } else if ((c & 0xf0) == 0xe0) {
            if (i + 2 >= n || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80)
                return 0;
            if (c == 0xe0 && s[i + 1] < 0xa0)
                return 0;
            i += 3;
        } else if ((c & 0xf8) == 0xf0) {
            if (i + 3 >= n || (s[i + 1] & 0xc0) != 0x80 ||
                (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80)
                return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static int utf16le_to_utf8(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap) {
    if (in_len == 0 || (in_len & 1U) != 0)
        return -1;
    size_t o = 0;
    int has_non_ascii = 0;
    for (size_t i = 0; i < in_len; i += 2) {
        uint16_t cp = rd_le16(in + i);
        if (cp == 0 || (cp >= 0xd800 && cp <= 0xdfff))
            return -1;
        if (cp < 0x80) {
            if (cp < 0x20)
                return -1;
            if (o + 1 > out_cap)
                return -1;
            out[o++] = (uint8_t)cp;
        } else if (cp < 0x800) {
            has_non_ascii = 1;
            if (o + 2 > out_cap)
                return -1;
            out[o++] = (uint8_t)(0xc0U | (cp >> 6));
            out[o++] = (uint8_t)(0x80U | (cp & 0x3fU));
        } else {
            has_non_ascii = 1;
            if (o + 3 > out_cap)
                return -1;
            out[o++] = (uint8_t)(0xe0U | (cp >> 12));
            out[o++] = (uint8_t)(0x80U | ((cp >> 6) & 0x3fU));
            out[o++] = (uint8_t)(0x80U | (cp & 0x3fU));
        }
    }
    if (!has_non_ascii || o == 0 || o > 255)
        return -1;
    return (int)o;
}

/*
 * Rewrite NAS_SERVING_SYSTEM (0x0024) TLV 0x12 (Current PLMN) when the
 * description field is non-UTF-8 UTF-16LE (e.g. "中国移动" = 2d 4e fd 56 fb 79 a8 52).
 */
static ssize_t fix_serving_sys_operator_utf8(uint8_t *buf, ssize_t ret, size_t buf_cap) {
    if (ret < 7)
        return ret;
    uint16_t mlen = rd_le16(buf + 5);
    size_t end = 7 + (size_t)mlen;
    if (end > (size_t)ret)
        return ret;

    size_t i = 7;
    while (i + 3 <= end) {
        uint8_t t = buf[i];
        uint16_t l = rd_le16(buf + i + 1);
        if (i + 3 + l > end)
            break;
        if (t == 0x12 && l >= 5) {
            uint8_t *v = buf + i + 3;
            uint8_t desc_len = v[4];
            if ((size_t)(5 + desc_len) <= l && desc_len >= 2 &&
                !is_valid_utf8(v + 5, desc_len)) {
                uint8_t utf8[256];
                int u8_len = utf16le_to_utf8(v + 5, desc_len, utf8, sizeof(utf8));
                if (u8_len > 0) {
                    int delta = u8_len - (int)desc_len;
                    size_t new_ret = (size_t)((ssize_t)ret + delta);
                    if (new_ret <= buf_cap && new_ret >= 7 &&
                        (int)l + delta <= 65535 && (int)mlen + delta <= 65535) {
                        size_t tail_off = i + 3 + 5 + desc_len;
                        size_t tail_len = (size_t)ret - tail_off;
                        memmove(buf + tail_off + delta, buf + tail_off, tail_len);
                        memcpy(v + 5, utf8, (size_t)u8_len);
                        v[4] = (uint8_t)u8_len;
                        wr_le16(buf + i + 1, (uint16_t)((int)l + delta));
                        wr_le16(buf + 5, (uint16_t)((int)mlen + delta));
                        return (ssize_t)new_ret;
                    }
                }
            }
            break;
        }
        i += 3 + l;
    }
    return ret;
}

static int serving_sys_is_registered(const uint8_t *buf, ssize_t ret) {
    if (ret < 7)
        return 0;
    uint16_t mlen = rd_le16(buf + 5);
    size_t end = 7 + (size_t)mlen;
    if (end > (size_t)ret)
        return 0;
    size_t i = 7;
    while (i + 3 <= end) {
        uint8_t t = buf[i];
        uint16_t l = rd_le16(buf + i + 1);
        if (i + 3 + l > end)
            break;
        if (t == 0x01 && l >= 1) {
            return buf[i + 3] == 0x01;
        }
        i += 3 + l;
    }
    return 0;
}

ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest_addr, socklen_t addrlen) {
    init_syms();

    /* Cache outgoing WMS_RAW_SEND (0x0020) so we can retry via 4G CSFB on 0x0035. */
    if (buf && len >= 7 && len <= sizeof(g_last_wms_req) && is_wms_addr(dest_addr, addrlen)) {
        const uint8_t *p = (const uint8_t *)buf;
        if (p[0] == QMI_FLAG_REQ && rd_le16(p + 3) == QMI_WMS_RAW_SEND) {
            pthread_mutex_lock(&g_lock);
            memcpy(g_last_wms_req, p, len);
            g_last_wms_len = len;
            g_last_wms_txn = rd_le16(p + 1);
            if (g_csfb_active)
                g_csfb_restore_at = mono_sec() + 15;
            pthread_mutex_unlock(&g_lock);
        }
    }

    ssize_t ret = real_sendto_fn(sockfd, buf, len, flags, dest_addr, addrlen);
    if (ret < 7 || !buf || !is_nas_addr(dest_addr, addrlen))
        return ret;

    const uint8_t *p = (const uint8_t *)buf;
    uint8_t qflag = p[0];
    uint16_t txn = rd_le16(p + 1);
    uint16_t msg_id = rd_le16(p + 3);
    if (qflag == QMI_FLAG_REQ && txn != TXN_NR5G_CFG && txn != TXN_NR5G_POLL &&
        (msg_id == QMI_NAS_IND_REG || msg_id == QMI_NAS_CFG_SIG1 ||
         msg_id == QMI_NAS_CFG_SIG2 || msg_id == QMI_NAS_SERVING_SYS ||
         msg_id == QMI_NAS_GET_SIG_INFO)) {
        const struct sockaddr_qrtr *sq = (const struct sockaddr_qrtr *)dest_addr;
        int need_cfg = (msg_id == QMI_NAS_CFG_SIG1 || msg_id == QMI_NAS_CFG_SIG2);
        pthread_mutex_lock(&g_lock);
        if (g_cfg_fd != sockfd || g_cfg_port != sq->sq_port) {
            g_cfg_fd = sockfd;
            g_cfg_port = sq->sq_port;
            g_last_poll_sec = mono_sec();
            need_cfg = 1;
        }
        pthread_mutex_unlock(&g_lock);
        if (need_cfg) {
            send_nr5g_cfg_and_poll(sockfd, sq, 1);
        }
    }
    return ret;
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
                 struct sockaddr *src_addr, socklen_t *addrlen) {
    init_syms();
    socklen_t orig_addrlen = addrlen ? *addrlen : 0;

retry:
    if (addrlen)
        *addrlen = orig_addrlen;
    ssize_t ret = real_recvfrom_fn(sockfd, buf, len, flags, src_addr, addrlen);
    if (ret <= 0 || !buf || !src_addr || !addrlen ||
        *addrlen < (socklen_t)sizeof(struct sockaddr_qrtr))
        return ret;

    const struct sockaddr_qrtr *sq = (const struct sockaddr_qrtr *)src_addr;
    if (sq->sq_family != AF_QIPCRTR)
        return ret;

    uint8_t *p = (uint8_t *)buf;

    /* 1. Sniff QRTR control announcements to track dynamic QMI NAS & WMS ports */
    if (sq->sq_port == QRTR_PORT_CTRL && ret >= 20) {
        uint32_t cmd = rd_le32(p + 0);
        uint32_t svc = rd_le32(p + 4);
        uint32_t node = rd_le32(p + 12);
        uint32_t port = rd_le32(p + 16);
        if (svc == QMI_SVC_NAS) {
            pthread_mutex_lock(&g_lock);
            if (cmd == QRTR_TYPE_NEW_SERVER) {
                g_nas_node = node;
                g_nas_port = port;
                g_nas_known = 1;
                g_cfg_port = 0;
            } else if (cmd == QRTR_TYPE_DEL_SERVER &&
                       g_nas_node == node && g_nas_port == port) {
                g_nas_known = 0;
                g_cfg_port = 0;
                g_csfb_active = 0;
            }
            pthread_mutex_unlock(&g_lock);
        } else if (svc == QMI_SVC_WMS) {
            pthread_mutex_lock(&g_lock);
            if (cmd == QRTR_TYPE_NEW_SERVER) {
                g_wms_node = node;
                g_wms_port = port;
                g_wms_known = 1;
            } else if (cmd == QRTR_TYPE_DEL_SERVER &&
                       g_wms_node == node && g_wms_port == port) {
                g_wms_known = 0;
            }
            pthread_mutex_unlock(&g_lock);
        }
        return ret;
    }

    /* 2. QMI WMS_RAW_SEND (0x0020): transparent 4G CSFB fallback on 0x0035 */
    if (ret >= 7 && is_wms_addr(src_addr, *addrlen)) {
        uint8_t qflag = p[0];
        uint16_t txn = rd_le16(p + 1);
        uint16_t msg_id = rd_le16(p + 3);
        if (qflag == QMI_FLAG_RESP && msg_id == QMI_WMS_RAW_SEND) {
            uint16_t err = 0;
            if (parse_qmi_result_err(p, (size_t)ret, &err) && err == QMI_ERR_NET_NOT_RDY) {
                ssize_t r2 = retry_sms_via_4g_csfb(p, len, txn);
                if (r2 >= 7)
                    return r2;
            }
        }
        return ret;
    }

    /* 3. Filter to QMI NAS responses/indications only */
    if (ret < 7 || !is_nas_addr(src_addr, *addrlen))
        return ret;

    uint8_t qflag = p[0];
    uint16_t txn = rd_le16(p + 1);
    uint16_t msg_id = rd_le16(p + 3);
    uint16_t msg_len = rd_le16(p + 5);
    if ((size_t)(7 + msg_len) > (size_t)ret)
        return ret;

    /* Swallow our internal NAS_CONFIG_SIG_INFO2 (0x006C) ACK */
    if (qflag == QMI_FLAG_RESP && txn == TXN_NR5G_CFG && msg_id == QMI_NAS_CFG_SIG2) {
        goto retry;
    }

    /* Convert our internal NAS_GET_SIGNAL_INFO (0x004F) reply into a 0x0051 IND */
    if (qflag == QMI_FLAG_RESP && txn == TXN_NR5G_POLL && msg_id == QMI_NAS_GET_SIG_INFO) {
        int has_lte = 0, has_nr = 0, has_nr_rsrq = 0;
        int16_t nr_rsrp = 0, nr_snr = 0, nr_rsrq = -10;
        if (parse_signal_tlvs(p + 7, msg_len, &has_lte, &has_nr,
                              &nr_rsrp, &nr_snr, &has_nr_rsrq, &nr_rsrq) &&
            !has_lte && len >= 23) {
            uint8_t lte_tlv[9];
            build_lte_tlv_from_nr(lte_tlv, nr_rsrp, nr_snr, has_nr_rsrq, nr_rsrq);
            p[0] = QMI_FLAG_IND;
            wr_le16(p + 1, 0);
            wr_le16(p + 3, QMI_NAS_SIG_INFO_IND);
            wr_le16(p + 5, 9 + 7);
            memcpy(p + 7, lte_tlv, 9);
            p[16] = 0x17;
            wr_le16(p + 17, 4);
            wr_le16(p + 19, (uint16_t)nr_rsrp);
            wr_le16(p + 21, (uint16_t)nr_snr);
            return 23;
        }
        goto retry;
    }

    /* Normal NAS_GET_SIGNAL_INFO (0x004F) / NAS_SIGNAL_INFO_IND (0x0051) */
    if ((qflag == QMI_FLAG_RESP && msg_id == QMI_NAS_GET_SIG_INFO) ||
        (qflag == QMI_FLAG_IND && msg_id == QMI_NAS_SIG_INFO_IND)) {
        int has_lte = 0, has_nr = 0, has_nr_rsrq = 0;
        int16_t nr_rsrp = 0, nr_snr = 0, nr_rsrq = -10;
        if (parse_signal_tlvs(p + 7, msg_len, &has_lte, &has_nr,
                              &nr_rsrp, &nr_snr, &has_nr_rsrq, &nr_rsrq) &&
            !has_lte && (size_t)(7 + msg_len + 9) <= len) {
            uint8_t lte_tlv[9];
            build_lte_tlv_from_nr(lte_tlv, nr_rsrp, nr_snr, has_nr_rsrq, nr_rsrq);
            memcpy(p + 7 + msg_len, lte_tlv, 9);
            uint16_t new_mlen = (uint16_t)(msg_len + 9);
            wr_le16(p + 5, new_mlen);
            return (ssize_t)(7 + new_mlen);
        }
        return ret;
    }

    /* NAS_SERVING_SYSTEM (0x0024): fix UTF-16LE operator + trigger NR5G signal poll once registered */
    if ((qflag == QMI_FLAG_RESP || qflag == QMI_FLAG_IND) && msg_id == QMI_NAS_SERVING_SYS) {
        if (serving_sys_is_registered(p, ret)) {
            time_t now = mono_sec();
            int do_poll = 0;
            pthread_mutex_lock(&g_lock);
            if (now == 0 || now - g_last_poll_sec >= 2) {
                g_last_poll_sec = now;
                do_poll = 1;
            }
            pthread_mutex_unlock(&g_lock);
            if (do_poll) {
                send_nr5g_cfg_and_poll(sockfd, sq, 0);
            }
        }
        return fix_serving_sys_operator_utf8(p, ret, len);
    }

    return ret;
}
