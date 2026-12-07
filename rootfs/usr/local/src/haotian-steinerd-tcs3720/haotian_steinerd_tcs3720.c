/*
 * libhaotian-steinerd-tcs3720.so — Clean LD_PRELOAD QMI SSC shim for steinerd
 * on Xiaomi 15 Pro (haotian / SM8750 / ams TCS3720ALSPRX).
 *
 * Fixes two Xiaomi ADSP Sensor Core issues without modifying /usr/bin/steinerd:
 * 1. Proximity: remaps "proximity" (Xiaomi's Android-HAL-dependent virtual
 *    proximity sensor) to "proximity_hw" (ams AG TCS3720ALSPRX real IR hardware
 *    proximity sensor, on-change SNS_PROXIMITY_EVENT msg=769).
 * 2. Ambient Light: remaps "ambient_light" (Xiaomi's OLED-compensation virtual
 *    ALS that reports 0.0 lux without Android Sensor HAL backlight updates) to
 *    "ambient_light_cal_strm" (real TCS3720 calibrated RGBC stream), runs it at
 *    5 Hz, normalizes by gain_idx and integration time, subtracts calibrated
 *    OLED backlight bleed from /sys/class/backlight/ae94000.dsi.0/actual_brightness,
 *    applies the factory sm8750_tcs3720_fb lux matrix, and patches data[0] in-place.
 *
 * Read-only with respect to ADSP/persist; never modifies /usr/bin/steinerd.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#ifndef QRTR_PORT_CTRL
#define QRTR_PORT_CTRL 0xfffffffeU
#endif

#define QRTR_TYPE_NEW_SERVER        4U
#define QRTR_TYPE_DEL_SERVER        5U
#define QMI_SVC_SSC                 400U

#define QMI_FLAG_REQ                0x00U
#define QMI_FLAG_IND                0x04U

#define QMI_SNS_CLIENT_REQ          0x0020U
#define QMI_SNS_CLIENT_REPORT_IND   0x0022U
#define QMI_SNS_CLIENT_JUMBO_IND    0x0024U

#define SSC_MSGID_ATTR_EVENT        128U
#define SSC_MSGID_SUID_REQ          512U
#define SSC_MSGID_STD_SENSOR_CFG    513U
#define SSC_MSGID_ON_CHANGE_CFG     514U
#define SSC_MSGID_SUID_EVENT        768U
#define SSC_MSGID_STD_SENSOR_EVENT  1025U

#define SSC_ATTRID_TYPE             1U

#define SUID_LOOKUP_LO              0xababababababababULL
#define SUID_LOOKUP_HI              0xababababababababULL

#define ALS_TARGET_HZ               5.0f

/* Factory sm8750_tcs3720_fb.json.tcs3720_fb_platform.als.coefficient */
#define LUX_COEF_C                  (0.0596407)
#define LUX_COEF_R                  (-0.0432835)
#define LUX_COEF_G                  (0.0961078)
#define LUX_COEF_B                  (-0.1291710)

/* Calibrated OLED bleed per backlight unit (0..4095) at gain_idx=11, atime=1000us
 * (midpoint of dark-UI and bright-UI measurements on ae94000.dsi.0). */
#define OLED_BLEED_C                (1.35)
#define OLED_BLEED_R                (0.52)
#define OLED_BLEED_G                (0.43)
#define OLED_BLEED_B                (0.34)

#define BACKLIGHT_PATH_ACTUAL "/sys/class/backlight/ae94000.dsi.0/actual_brightness"
#define BACKLIGHT_PATH_SET    "/sys/class/backlight/ae94000.dsi.0/brightness"

typedef ssize_t (*sendto_fn)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
typedef ssize_t (*recvfrom_fn)(int, void *, size_t, int, struct sockaddr *, socklen_t *);

static sendto_fn real_sendto_fn = NULL;
static recvfrom_fn real_recvfrom_fn = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_ssc_known = 0;
static uint32_t g_ssc_node = 0;
static uint32_t g_ssc_port = 0;

static int g_prox_suid_known = 0;
static uint64_t g_prox_lo = 0, g_prox_hi = 0;

static int g_als_suid_known = 0;
static uint64_t g_als_lo = 0, g_als_hi = 0;

static int g_als_sub_logged = 0;
static int g_lux_init = 0;
static double g_lux_ema = 0.0;
static double g_lux_reported = 0.0;

static int64_t g_bl_cache_ms = -1000;
static double g_bl_cache_val = 0.0;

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

static inline uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline float rd_le_f32(const uint8_t *p) {
    uint32_t u = rd_le32(p);
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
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

static inline void wr_le_f32(uint8_t *p, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    wr_le32(p, u);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    return 0;
}

static double read_backlight_cached(void) {
    int64_t now = mono_ms();
    pthread_mutex_lock(&g_lock);
    if (now - g_bl_cache_ms < 100) {
        double v = g_bl_cache_val;
        pthread_mutex_unlock(&g_lock);
        return v;
    }
    pthread_mutex_unlock(&g_lock);

    double val = 0.0;
    int fd = open(BACKLIGHT_PATH_ACTUAL, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        fd = open(BACKLIGHT_PATH_SET, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[32];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            char *end = NULL;
            long b = strtol(buf, &end, 10);
            if (end != buf) {
                if (b < 0) b = 0;
                if (b > 4095) b = 4095;
                val = (double)b;
            }
        }
    }

    pthread_mutex_lock(&g_lock);
    g_bl_cache_ms = now;
    g_bl_cache_val = val;
    pthread_mutex_unlock(&g_lock);
    return val;
}

/* ---------- Minimal bounds-checked protobuf wire helpers ---------- */

static int pb_read_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out) {
    uint64_t val = 0;
    unsigned shift = 0;
    while (*pos < len && shift < 64) {
        uint8_t b = buf[(*pos)++];
        val |= (uint64_t)(b & 0x7fU) << shift;
        if ((b & 0x80U) == 0) {
            *out = val;
            return 1;
        }
        shift += 7;
    }
    return 0;
}

static int pb_write_varint(uint8_t *out, size_t cap, size_t *pos, uint64_t val) {
    do {
        if (*pos >= cap)
            return 0;
        uint8_t b = (uint8_t)(val & 0x7fU);
        val >>= 7;
        if (val)
            b |= 0x80U;
        out[(*pos)++] = b;
    } while (val);
    return 1;
}

static int pb_write_bytes_field(uint8_t *out, size_t cap, size_t *pos,
                                uint32_t field_num, const uint8_t *data, size_t dlen) {
    uint64_t tag = ((uint64_t)field_num << 3) | 2ULL;
    if (!pb_write_varint(out, cap, pos, tag))
        return 0;
    if (!pb_write_varint(out, cap, pos, (uint64_t)dlen))
        return 0;
    if (*pos + dlen > cap)
        return 0;
    if (dlen > 0)
        memcpy(out + *pos, data, dlen);
    *pos += dlen;
    return 1;
}

static int pb_write_fixed32_field(uint8_t *out, size_t cap, size_t *pos,
                                  uint32_t field_num, uint32_t val) {
    uint64_t tag = ((uint64_t)field_num << 3) | 5ULL;
    if (!pb_write_varint(out, cap, pos, tag))
        return 0;
    if (*pos + 4 > cap)
        return 0;
    wr_le32(out + *pos, val);
    *pos += 4;
    return 1;
}

static int pb_skip_field(const uint8_t *buf, size_t len, size_t *pos, uint32_t wire_type) {
    uint64_t tmp;
    switch (wire_type) {
    case 0:
        return pb_read_varint(buf, len, pos, &tmp);
    case 1:
        if (*pos + 8 > len) return 0;
        *pos += 8;
        return 1;
    case 2:
        if (!pb_read_varint(buf, len, pos, &tmp)) return 0;
        if (tmp > len - *pos) return 0;
        *pos += (size_t)tmp;
        return 1;
    case 5:
        if (*pos + 4 > len) return 0;
        *pos += 4;
        return 1;
    default:
        return 0;
    }
}

static int pb_parse_suid(const uint8_t *buf, size_t len, uint64_t *lo, uint64_t *hi) {
    size_t pos = 0;
    int got_lo = 0, got_hi = 0;
    while (pos < len) {
        uint64_t tag;
        if (!pb_read_varint(buf, len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 1 && pos + 8 <= len) {
            *lo = rd_le64(buf + pos);
            pos += 8;
            got_lo = 1;
        } else if (fn == 2 && wt == 1 && pos + 8 <= len) {
            *hi = rd_le64(buf + pos);
            pos += 8;
            got_hi = 1;
        } else {
            if (!pb_skip_field(buf, len, &pos, wt))
                return 0;
        }
    }
    return got_lo && got_hi;
}

static int is_ssc_addr(const struct sockaddr *sa, socklen_t salen) {
    if (!sa || salen < (socklen_t)sizeof(struct sockaddr_qrtr))
        return 0;
    const struct sockaddr_qrtr *sq = (const struct sockaddr_qrtr *)sa;
    if (sq->sq_family != AF_QIPCRTR)
        return 0;
    pthread_mutex_lock(&g_lock);
    int match = g_ssc_known && sq->sq_node == g_ssc_node && sq->sq_port == g_ssc_port;
    pthread_mutex_unlock(&g_lock);
    return match;
}

/* ---------- Outgoing SNS_CLIENT_REQ (0x0020) rewriting ---------- */

static int rewrite_suid_req_payload(const uint8_t *in, size_t in_len,
                                    uint8_t *out, size_t cap, size_t *out_len) {
    size_t pos = 0, opos = 0;
    int changed = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            uint64_t slen;
            if (!pb_read_varint(in, in_len, &pos, &slen) || slen > in_len - pos)
                return 0;
            const char *s = (const char *)(in + pos);
            const char *rep = NULL;
            if (slen == 9 && memcmp(s, "proximity", 9) == 0) {
                rep = "proximity_hw";
            } else if (slen == 13 && memcmp(s, "ambient_light", 13) == 0) {
                rep = "ambient_light_cal_strm";
            }
            pos += (size_t)slen;
            if (rep) {
                if (!pb_write_bytes_field(out, cap, &opos, 1,
                                          (const uint8_t *)rep, strlen(rep)))
                    return 0;
                changed = 1;
                fprintf(stderr, "haotian-steinerd: remap SUID query '%.*s' -> '%s'\n",
                        (int)slen, s, rep);
                continue;
            }
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
        size_t flen = pos - fstart;
        if (opos + flen > cap)
            return 0;
        memcpy(out + opos, in + fstart, flen);
        opos += flen;
    }
    *out_len = opos;
    return changed;
}

static int rewrite_std_req_replace_payload(const uint8_t *in, size_t in_len,
                                           const uint8_t *new_pl, size_t new_pl_len,
                                           uint8_t *out, size_t cap, size_t *out_len) {
    size_t pos = 0, opos = 0;
    int wrote_pl = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (!pb_skip_field(in, in_len, &pos, wt))
            return 0;
        if (fn == 2 && wt == 2) {
            if (!pb_write_bytes_field(out, cap, &opos, 2, new_pl, new_pl_len))
                return 0;
            wrote_pl = 1;
        } else {
            size_t flen = pos - fstart;
            if (opos + flen > cap)
                return 0;
            memcpy(out + opos, in + fstart, flen);
            opos += flen;
        }
    }
    if (!wrote_pl) {
        if (!pb_write_bytes_field(out, cap, &opos, 2, new_pl, new_pl_len))
            return 0;
    }
    *out_len = opos;
    return 1;
}

static int extract_std_req_payload(const uint8_t *in, size_t in_len,
                                   const uint8_t **pl, size_t *pl_len) {
    size_t pos = 0;
    *pl = NULL;
    *pl_len = 0;
    while (pos < in_len) {
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 2 && wt == 2) {
            uint64_t slen;
            if (!pb_read_varint(in, in_len, &pos, &slen) || slen > in_len - pos)
                return 0;
            *pl = in + pos;
            *pl_len = (size_t)slen;
            return 1;
        }
        if (!pb_skip_field(in, in_len, &pos, wt))
            return 0;
    }
    return 1;
}

static int parse_sample_rate_cfg(const uint8_t *in, size_t in_len, float *rate) {
    size_t pos = 0;
    while (pos < in_len) {
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 5 && pos + 4 <= in_len) {
            *rate = rd_le_f32(in + pos);
            return 1;
        }
        if (!pb_skip_field(in, in_len, &pos, wt))
            return 0;
    }
    return 0;
}

static int maybe_rewrite_outgoing_ssc(const uint8_t *pkt, size_t len,
                                      uint8_t *out, size_t cap, size_t *out_len) {
    if (len < 7 || pkt[0] != QMI_FLAG_REQ)
        return 0;
    uint16_t qmi_msg_id = rd_le16(pkt + 3);
    uint16_t qmi_msg_len = rd_le16(pkt + 5);
    if (qmi_msg_id != QMI_SNS_CLIENT_REQ || 7U + qmi_msg_len > len)
        return 0;

    /* Locate TLV 0x01 */
    size_t qend = 7U + qmi_msg_len;
    size_t off = 7;
    size_t tlv1_off = 0, tlv1_len = 0;
    int found = 0;
    while (off + 3 <= qend) {
        uint8_t tt = pkt[off];
        uint16_t tl = rd_le16(pkt + off + 1);
        if (off + 3 + tl > qend)
            return 0;
        if (tt == 0x01) {
            tlv1_off = off;
            tlv1_len = tl;
            found = 1;
            break;
        }
        off += 3 + tl;
    }
    if (!found || tlv1_len < 2)
        return 0;

    const uint8_t *tlv1_val = pkt + tlv1_off + 3;
    uint16_t pb_len = rd_le16(tlv1_val);
    if (2U + pb_len > tlv1_len)
        return 0;
    const uint8_t *pb = tlv1_val + 2;

    /* First scan sns_client_request_msg for suid, msg_id, request */
    size_t pos = 0;
    uint64_t suid_lo = 0, suid_hi = 0;
    int has_suid = 0, has_msgid = 0;
    uint32_t ssc_msgid = 0;
    const uint8_t *req_slice = NULL;
    size_t req_len = 0;

    while (pos < pb_len) {
        uint64_t tag;
        if (!pb_read_varint(pb, pb_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(pb, pb_len, &pos, &sl) || sl > pb_len - pos)
                return 0;
            has_suid = pb_parse_suid(pb + pos, (size_t)sl, &suid_lo, &suid_hi);
            pos += (size_t)sl;
        } else if (fn == 2 && wt == 5 && pos + 4 <= pb_len) {
            ssc_msgid = rd_le32(pb + pos);
            has_msgid = 1;
            pos += 4;
        } else if (fn == 4 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(pb, pb_len, &pos, &sl) || sl > pb_len - pos)
                return 0;
            req_slice = pb + pos;
            req_len = (size_t)sl;
            pos += (size_t)sl;
        } else {
            if (!pb_skip_field(pb, pb_len, &pos, wt))
                return 0;
        }
    }
    if (!has_suid || !has_msgid)
        return 0;

    uint32_t new_ssc_msgid = ssc_msgid;
    uint8_t new_req[512];
    size_t new_req_len = 0;
    int need_rebuild = 0;

    if (ssc_msgid == SSC_MSGID_SUID_REQ &&
        suid_lo == SUID_LOOKUP_LO && suid_hi == SUID_LOOKUP_HI &&
        req_slice != NULL) {
        const uint8_t *pl = NULL;
        size_t pl_len = 0;
        if (extract_std_req_payload(req_slice, req_len, &pl, &pl_len) && pl) {
            uint8_t new_pl[128];
            size_t new_pl_len = 0;
            if (rewrite_suid_req_payload(pl, pl_len, new_pl, sizeof(new_pl), &new_pl_len)) {
                if (rewrite_std_req_replace_payload(req_slice, req_len, new_pl, new_pl_len,
                                                    new_req, sizeof(new_req), &new_req_len)) {
                    need_rebuild = 1;
                }
            }
        }
    } else {
        pthread_mutex_lock(&g_lock);
        int is_als = g_als_suid_known && suid_lo == g_als_lo && suid_hi == g_als_hi;
        pthread_mutex_unlock(&g_lock);

        if (is_als && (ssc_msgid == SSC_MSGID_ON_CHANGE_CFG || ssc_msgid == SSC_MSGID_STD_SENSOR_CFG)) {
            int rewrite_als_cfg = 0;
            if (ssc_msgid == SSC_MSGID_ON_CHANGE_CFG) {
                rewrite_als_cfg = 1;
            } else if (req_slice != NULL) {
                const uint8_t *pl = NULL;
                size_t pl_len = 0;
                float cur_rate = 0.0f;
                if (!extract_std_req_payload(req_slice, req_len, &pl, &pl_len) ||
                    !pl || !parse_sample_rate_cfg(pl, pl_len, &cur_rate) ||
                    cur_rate < 1.0f || cur_rate > ALS_TARGET_HZ) {
                    rewrite_als_cfg = 1;
                }
            }
            if (rewrite_als_cfg) {
                uint8_t cfg_pl[5];
                cfg_pl[0] = 0x0d; /* field 1 (sample_rate), wire type 5 (float) */
                wr_le_f32(cfg_pl + 1, ALS_TARGET_HZ);
                new_ssc_msgid = SSC_MSGID_STD_SENSOR_CFG;
                if (req_slice) {
                    if (rewrite_std_req_replace_payload(req_slice, req_len, cfg_pl, sizeof(cfg_pl),
                                                        new_req, sizeof(new_req), &new_req_len)) {
                        need_rebuild = 1;
                    }
                } else {
                    size_t tmp = 0;
                    if (pb_write_bytes_field(new_req, sizeof(new_req), &tmp, 2, cfg_pl, sizeof(cfg_pl))) {
                        new_req_len = tmp;
                        need_rebuild = 1;
                    }
                }
                if (need_rebuild && !g_als_sub_logged) {
                    g_als_sub_logged = 1;
                    fprintf(stderr, "haotian-steinerd: subscribing ambient_light_cal_strm at %.1f Hz (msg %u -> %u)\n",
                            (double)ALS_TARGET_HZ, ssc_msgid, new_ssc_msgid);
                }
            }
        }
    }

    if (!need_rebuild)
        return 0;

    /* Rebuild sns_client_request_msg */
    uint8_t new_pb[1024];
    size_t opos = 0;
    int wrote_req = 0;
    pos = 0;
    while (pos < pb_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(pb, pb_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (!pb_skip_field(pb, pb_len, &pos, wt))
            return 0;
        if (fn == 2 && wt == 5) {
            if (!pb_write_fixed32_field(new_pb, sizeof(new_pb), &opos, 2, new_ssc_msgid))
                return 0;
        } else if (fn == 4 && wt == 2) {
            if (!pb_write_bytes_field(new_pb, sizeof(new_pb), &opos, 4, new_req, new_req_len))
                return 0;
            wrote_req = 1;
        } else {
            size_t flen = pos - fstart;
            if (opos + flen > sizeof(new_pb))
                return 0;
            memcpy(new_pb + opos, pb + fstart, flen);
            opos += flen;
        }
    }
    if (!wrote_req) {
        if (!pb_write_bytes_field(new_pb, sizeof(new_pb), &opos, 4, new_req, new_req_len))
            return 0;
    }

    /* Rebuild full QMI message, replacing TLV 0x01 */
    size_t pre_len = tlv1_off;
    size_t post_off = tlv1_off + 3 + tlv1_len;
    size_t post_len = qend - post_off;
    size_t new_tlv1_len = 2U + opos;
    size_t new_total = pre_len + 3U + new_tlv1_len + post_len;
    if (new_total > cap || new_tlv1_len > 0xffffU || new_total - 7U > 0xffffU)
        return 0;

    memcpy(out, pkt, pre_len);
    out[pre_len] = 0x01;
    wr_le16(out + pre_len + 1, (uint16_t)new_tlv1_len);
    wr_le16(out + pre_len + 3, (uint16_t)opos);
    memcpy(out + pre_len + 5, new_pb, opos);
    if (post_len > 0)
        memcpy(out + pre_len + 5 + opos, pkt + post_off, post_len);
    wr_le16(out + 5, (uint16_t)(new_total - 7U));
    *out_len = new_total;
    return 1;
}

/* ---------- Incoming SNS_CLIENT_REPORT_IND / JUMBO_IND handling ---------- */

static void patch_als_sensor_event_inplace(uint8_t *pl, size_t pl_len) {
    float vals[16];
    size_t nvals = 0;
    uint8_t *val0_ptr = NULL;

    size_t pos = 0;
    while (pos < pl_len) {
        uint64_t tag;
        if (!pb_read_varint(pl, pl_len, &pos, &tag))
            return;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            /* Packed repeated float */
            uint64_t sl;
            if (!pb_read_varint(pl, pl_len, &pos, &sl) || sl > pl_len - pos)
                return;
            size_t cnt = (size_t)(sl / 4U);
            for (size_t i = 0; i < cnt && nvals < 16; i++) {
                if (nvals == 0)
                    val0_ptr = pl + pos + i * 4U;
                vals[nvals++] = rd_le_f32(pl + pos + i * 4U);
            }
            pos += (size_t)sl;
        } else if (fn == 1 && wt == 5 && pos + 4 <= pl_len) {
            /* Unpacked repeated float */
            if (nvals < 16) {
                if (nvals == 0)
                    val0_ptr = pl + pos;
                vals[nvals++] = rd_le_f32(pl + pos);
            }
            pos += 4;
        } else {
            if (!pb_skip_field(pl, pl_len, &pos, wt))
                return;
        }
    }

    if (!val0_ptr || nvals < 8)
        return;

    double gain_base = (double)vals[2];
    double atime_us = (double)vals[3];
    if (!isfinite(atime_us) || atime_us < 100.0)
        atime_us = 1000.0;
    if (atime_us > 1000000.0)
        atime_us = 1000000.0;
    if (!isfinite(gain_base) || gain_base < 0.0 || gain_base > 13.0)
        gain_base = 11.0;

    static const double bleed[4] = {
        OLED_BLEED_C, OLED_BLEED_R, OLED_BLEED_G, OLED_BLEED_B
    };
    double bl = read_backlight_cached();
    double eff[4];

    for (int i = 0; i < 4; i++) {
        double raw = (double)vals[4 + i];
        if (!isfinite(raw) || raw < 0.0)
            raw = 0.0;
        double g = gain_base;
        if (nvals >= 12 && isfinite((double)vals[8 + i]) &&
            vals[8 + i] >= 0.0f && vals[8 + i] <= 13.0f) {
            g = (double)vals[8 + i];
        }
        int g_int = (int)lround(g);
        if (g_int < 0) g_int = 0;
        if (g_int > 13) g_int = 13;
        double scale = ldexp(1.0, 11 - g_int) * (1000.0 / atime_us);
        double norm = raw * scale;
        double c = norm - bleed[i] * bl;
        if (c < 0.0) c = 0.0;
        eff[i] = c;
    }

    double lux = LUX_COEF_C * eff[0] +
                 LUX_COEF_R * eff[1] +
                 LUX_COEF_G * eff[2] +
                 LUX_COEF_B * eff[3];
    if (!isfinite(lux) || lux < 0.0)
        lux = 0.0;
    if (lux > 100000.0)
        lux = 100000.0;

    pthread_mutex_lock(&g_lock);
    if (!g_lux_init) {
        g_lux_ema = lux;
        g_lux_reported = floor(lux * 10.0 + 0.5) / 10.0;
        g_lux_init = 1;
    } else {
        if (fabs(lux - g_lux_ema) > 30.0 ||
            (g_lux_ema > 1.0 && fabs(lux - g_lux_ema) / g_lux_ema > 0.35)) {
            g_lux_ema = lux;
        } else {
            g_lux_ema = 0.4 * lux + 0.6 * g_lux_ema;
        }
        double thresh = fmax(1.0, 0.02 * g_lux_reported);
        if (fabs(g_lux_ema - g_lux_reported) >= thresh ||
            (g_lux_ema < 0.5 && g_lux_reported >= 0.5)) {
            g_lux_reported = floor(g_lux_ema * 10.0 + 0.5) / 10.0;
        }
    }
    float out_lux = (float)g_lux_reported;
    pthread_mutex_unlock(&g_lock);

    wr_le_f32(val0_ptr, out_lux);
}

static int rewrite_suid_event_payload(const uint8_t *in, size_t in_len,
                                      uint8_t *out, size_t cap, size_t *out_len) {
    /* First scan for data_type and first SUID */
    size_t pos = 0;
    const char *dt = NULL;
    size_t dt_len = 0;
    uint64_t first_lo = 0, first_hi = 0;
    int got_suid = 0;

    while (pos < in_len) {
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            dt = (const char *)(in + pos);
            dt_len = (size_t)sl;
            pos += (size_t)sl;
        } else if (fn == 2 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            if (!got_suid) {
                got_suid = pb_parse_suid(in + pos, (size_t)sl, &first_lo, &first_hi);
            }
            pos += (size_t)sl;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
    }

    if (!dt)
        return 0;

    const char *rep = NULL;
    if (dt_len == 12 && memcmp(dt, "proximity_hw", 12) == 0) {
        rep = "proximity";
        if (got_suid) {
            pthread_mutex_lock(&g_lock);
            g_prox_lo = first_lo;
            g_prox_hi = first_hi;
            g_prox_suid_known = 1;
            pthread_mutex_unlock(&g_lock);
            fprintf(stderr, "haotian-steinerd: bound proximity -> proximity_hw (%016llx%016llx)\n",
                    (unsigned long long)first_hi, (unsigned long long)first_lo);
        }
    } else if (dt_len == 22 && memcmp(dt, "ambient_light_cal_strm", 22) == 0) {
        rep = "ambient_light";
        if (got_suid) {
            pthread_mutex_lock(&g_lock);
            g_als_lo = first_lo;
            g_als_hi = first_hi;
            g_als_suid_known = 1;
            g_als_sub_logged = 0;
            pthread_mutex_unlock(&g_lock);
            fprintf(stderr, "haotian-steinerd: bound ambient_light -> ambient_light_cal_strm (%016llx%016llx)\n",
                    (unsigned long long)first_hi, (unsigned long long)first_lo);
        }
    } else {
        return 0;
    }

    size_t opos = 0;
    pos = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (!pb_skip_field(in, in_len, &pos, wt))
            return 0;
        if (fn == 1 && wt == 2) {
            if (!pb_write_bytes_field(out, cap, &opos, 1, (const uint8_t *)rep, strlen(rep)))
                return 0;
        } else {
            size_t flen = pos - fstart;
            if (opos + flen > cap)
                return 0;
            memcpy(out + opos, in + fstart, flen);
            opos += flen;
        }
    }
    *out_len = opos;
    return 1;
}

/* Rewrite ATTRID_TYPE string value inside sns_std_attr_value_data */
static int rewrite_attr_val_data(const uint8_t *in, size_t in_len,
                                 uint8_t *out, size_t cap, size_t *out_len) {
    size_t pos = 0, opos = 0;
    int changed = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 2 && wt == 2) { /* str */
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            const char *s = (const char *)(in + pos);
            const char *rep = NULL;
            if (sl == 12 && memcmp(s, "proximity_hw", 12) == 0)
                rep = "proximity";
            else if (sl == 22 && memcmp(s, "ambient_light_cal_strm", 22) == 0)
                rep = "ambient_light";
            pos += (size_t)sl;
            if (rep) {
                if (!pb_write_bytes_field(out, cap, &opos, 2, (const uint8_t *)rep, strlen(rep)))
                    return 0;
                changed = 1;
                continue;
            }
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
        size_t flen = pos - fstart;
        if (opos + flen > cap)
            return 0;
        memcpy(out + opos, in + fstart, flen);
        opos += flen;
    }
    *out_len = opos;
    return changed;
}

static int rewrite_attr_value(const uint8_t *in, size_t in_len,
                              uint8_t *out, size_t cap, size_t *out_len) {
    size_t pos = 0, opos = 0;
    int changed = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            uint8_t sub[128];
            size_t sub_len = 0;
            if (rewrite_attr_val_data(in + pos, (size_t)sl, sub, sizeof(sub), &sub_len)) {
                if (!pb_write_bytes_field(out, cap, &opos, 1, sub, sub_len))
                    return 0;
                changed = 1;
                pos += (size_t)sl;
                continue;
            }
            pos += (size_t)sl;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
        size_t flen = pos - fstart;
        if (opos + flen > cap)
            return 0;
        memcpy(out + opos, in + fstart, flen);
        opos += flen;
    }
    *out_len = opos;
    return changed;
}

static int rewrite_attr_entry(const uint8_t *in, size_t in_len,
                              uint8_t *out, size_t cap, size_t *out_len) {
    /* Only rewrite if attr_id (field 1) == SSC_ATTRID_TYPE (1) */
    size_t pos = 0;
    uint64_t attr_id = 0;
    int has_id = 0;
    while (pos < in_len) {
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 0) {
            if (!pb_read_varint(in, in_len, &pos, &attr_id))
                return 0;
            has_id = 1;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
    }
    if (!has_id || attr_id != SSC_ATTRID_TYPE)
        return 0;

    size_t opos = 0;
    int changed = 0;
    pos = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 2 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            uint8_t sub[160];
            size_t sub_len = 0;
            if (rewrite_attr_value(in + pos, (size_t)sl, sub, sizeof(sub), &sub_len)) {
                if (!pb_write_bytes_field(out, cap, &opos, 2, sub, sub_len))
                    return 0;
                changed = 1;
                pos += (size_t)sl;
                continue;
            }
            pos += (size_t)sl;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
        size_t flen = pos - fstart;
        if (opos + flen > cap)
            return 0;
        memcpy(out + opos, in + fstart, flen);
        opos += flen;
    }
    *out_len = opos;
    return changed;
}

static int rewrite_attr_event_payload(const uint8_t *in, size_t in_len,
                                      uint8_t *out, size_t cap, size_t *out_len) {
    size_t pos = 0, opos = 0;
    int changed = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            uint8_t sub[256];
            size_t sub_len = 0;
            if (rewrite_attr_entry(in + pos, (size_t)sl, sub, sizeof(sub), &sub_len)) {
                if (!pb_write_bytes_field(out, cap, &opos, 1, sub, sub_len))
                    return 0;
                changed = 1;
                pos += (size_t)sl;
                continue;
            }
            pos += (size_t)sl;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
        size_t flen = pos - fstart;
        if (opos + flen > cap)
            return 0;
        memcpy(out + opos, in + fstart, flen);
        opos += flen;
    }
    *out_len = opos;
    return changed;
}

static int rewrite_client_event(const uint8_t *in, size_t in_len,
                                int is_suid_lookup, int is_mapped_sensor,
                                uint8_t *out, size_t cap, size_t *out_len) {
    /* Scan for msg_id (field 1, varint) and payload (field 3, bytes) */
    size_t pos = 0;
    uint64_t msg_id = 0;
    int has_msgid = 0;
    while (pos < in_len) {
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 5 && pos + 4 <= in_len) {
            msg_id = rd_le32(in + pos);
            pos += 4;
            has_msgid = 1;
        } else if (fn == 1 && wt == 0) {
            if (!pb_read_varint(in, in_len, &pos, &msg_id))
                return 0;
            has_msgid = 1;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
    }
    if (!has_msgid)
        return 0;
    if (!(is_suid_lookup && msg_id == SSC_MSGID_SUID_EVENT) &&
        !(is_mapped_sensor && msg_id == SSC_MSGID_ATTR_EVENT)) {
        return 0;
    }

    size_t opos = 0;
    int changed = 0;
    pos = 0;
    while (pos < in_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(in, in_len, &pos, &tag))
            return 0;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 3 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(in, in_len, &pos, &sl) || sl > in_len - pos)
                return 0;
            uint8_t *sub = (uint8_t *)malloc((size_t)sl + 64);
            if (!sub)
                return 0;
            size_t sub_len = 0;
            int ok = 0;
            if (is_suid_lookup && msg_id == SSC_MSGID_SUID_EVENT) {
                ok = rewrite_suid_event_payload(in + pos, (size_t)sl, sub, (size_t)sl + 64, &sub_len);
            } else if (is_mapped_sensor && msg_id == SSC_MSGID_ATTR_EVENT) {
                ok = rewrite_attr_event_payload(in + pos, (size_t)sl, sub, (size_t)sl + 64, &sub_len);
            }
            if (ok) {
                int w = pb_write_bytes_field(out, cap, &opos, 3, sub, sub_len);
                free(sub);
                if (!w) return 0;
                changed = 1;
                pos += (size_t)sl;
                continue;
            }
            free(sub);
            pos += (size_t)sl;
        } else {
            if (!pb_skip_field(in, in_len, &pos, wt))
                return 0;
        }
        size_t flen = pos - fstart;
        if (opos + flen > cap)
            return 0;
        memcpy(out + opos, in + fstart, flen);
        opos += flen;
    }
    *out_len = opos;
    return changed;
}

static ssize_t process_incoming_ssc(uint8_t *pkt, ssize_t ret) {
    if (ret < 7 || pkt[0] != QMI_FLAG_IND)
        return ret;
    uint16_t qmi_msg_id = rd_le16(pkt + 3);
    uint16_t qmi_msg_len = rd_le16(pkt + 5);
    if ((qmi_msg_id != QMI_SNS_CLIENT_REPORT_IND && qmi_msg_id != QMI_SNS_CLIENT_JUMBO_IND) ||
        7U + qmi_msg_len > (size_t)ret) {
        return ret;
    }

    size_t hdr_sz = (qmi_msg_id == QMI_SNS_CLIENT_JUMBO_IND) ? 4U : 2U;
    size_t qend = 7U + qmi_msg_len;
    size_t off = 7;
    size_t tlv2_off = 0, tlv2_len = 0;
    int found = 0;
    while (off + 3 <= qend) {
        uint8_t tt = pkt[off];
        uint16_t tl = rd_le16(pkt + off + 1);
        if (off + 3 + tl > qend)
            return ret;
        if (tt == 0x02) {
            tlv2_off = off;
            tlv2_len = tl;
            found = 1;
            break;
        }
        off += 3 + tl;
    }
    if (!found || tlv2_len < hdr_sz)
        return ret;

    uint8_t *tlv2_val = pkt + tlv2_off + 3;
    uint32_t pb_len = (hdr_sz == 4U) ? rd_le32(tlv2_val) : rd_le16(tlv2_val);
    if (hdr_sz + pb_len > tlv2_len)
        return ret;
    uint8_t *pb = tlv2_val + hdr_sz;

    /* Extract top-level SUID from sns_client_event_msg (field 1) */
    uint64_t suid_lo = 0, suid_hi = 0;
    int has_suid = 0;
    size_t pos = 0;
    while (pos < pb_len) {
        uint64_t tag;
        if (!pb_read_varint(pb, pb_len, &pos, &tag))
            return ret;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 1 && wt == 2) {
            uint64_t sl;
            if (!pb_read_varint(pb, pb_len, &pos, &sl) || sl > pb_len - pos)
                return ret;
            has_suid = pb_parse_suid(pb + pos, (size_t)sl, &suid_lo, &suid_hi);
            break;
        }
        if (!pb_skip_field(pb, pb_len, &pos, wt))
            return ret;
    }
    if (!has_suid)
        return ret;

    int is_suid_lookup = (suid_lo == SUID_LOOKUP_LO && suid_hi == SUID_LOOKUP_HI);
    pthread_mutex_lock(&g_lock);
    int is_als = g_als_suid_known && suid_lo == g_als_lo && suid_hi == g_als_hi;
    int is_prox = g_prox_suid_known && suid_lo == g_prox_lo && suid_hi == g_prox_hi;
    pthread_mutex_unlock(&g_lock);

    if (!is_suid_lookup && !is_als && !is_prox)
        return ret;

    /* Fast path: in-place lux patch for ALS msg=1025 events */
    if (is_als) {
        pos = 0;
        while (pos < pb_len) {
            uint64_t tag;
            if (!pb_read_varint(pb, pb_len, &pos, &tag))
                break;
            uint32_t fn = (uint32_t)(tag >> 3);
            uint32_t wt = (uint32_t)(tag & 7U);
            if (fn == 2 && wt == 2) {
                uint64_t elen;
                if (!pb_read_varint(pb, pb_len, &pos, &elen) || elen > pb_len - pos)
                    break;
                uint8_t *ev = pb + pos;
                size_t epos = 0;
                uint64_t emsg = 0;
                uint8_t *epl = NULL;
                size_t epl_len = 0;
                while (epos < elen) {
                    uint64_t etag;
                    if (!pb_read_varint(ev, (size_t)elen, &epos, &etag))
                        break;
                    uint32_t efn = (uint32_t)(etag >> 3);
                    uint32_t ewt = (uint32_t)(etag & 7U);
                    if (efn == 1 && ewt == 5 && epos + 4 <= (size_t)elen) {
                        emsg = rd_le32(ev + epos);
                        epos += 4;
                    } else if (efn == 1 && ewt == 0) {
                        if (!pb_read_varint(ev, (size_t)elen, &epos, &emsg))
                            break;
                    } else if (efn == 3 && ewt == 2) {
                        uint64_t pll;
                        if (!pb_read_varint(ev, (size_t)elen, &epos, &pll) || pll > (size_t)elen - epos)
                            break;
                        epl = ev + epos;
                        epl_len = (size_t)pll;
                        epos += (size_t)pll;
                    } else {
                        if (!pb_skip_field(ev, (size_t)elen, &epos, ewt))
                            break;
                    }
                }
                if (emsg == SSC_MSGID_STD_SENSOR_EVENT && epl && epl_len > 0) {
                    patch_als_sensor_event_inplace(epl, epl_len);
                }
                pos += (size_t)elen;
            } else {
                if (!pb_skip_field(pb, pb_len, &pos, wt))
                    break;
            }
        }
    }

    /* Check if any event is a SUID_EVENT (768) or ATTR_EVENT (128) needing string remap */
    int has_rewrite_candidate = 0;
    pos = 0;
    while (pos < pb_len) {
        uint64_t tag;
        if (!pb_read_varint(pb, pb_len, &pos, &tag))
            return ret;
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 2 && wt == 2) {
            uint64_t elen;
            if (!pb_read_varint(pb, pb_len, &pos, &elen) || elen > pb_len - pos)
                return ret;
            const uint8_t *ev = pb + pos;
            size_t epos = 0;
            while (epos < elen) {
                uint64_t etag;
                if (!pb_read_varint(ev, (size_t)elen, &epos, &etag))
                    break;
                uint32_t efn = (uint32_t)(etag >> 3);
                uint32_t ewt = (uint32_t)(etag & 7U);
                if (efn == 1 && (ewt == 5 || ewt == 0)) {
                    uint64_t emsg = 0;
                    int got = 0;
                    if (ewt == 5 && epos + 4 <= (size_t)elen) {
                        emsg = rd_le32(ev + epos);
                        epos += 4;
                        got = 1;
                    } else if (ewt == 0 && pb_read_varint(ev, (size_t)elen, &epos, &emsg)) {
                        got = 1;
                    }
                    if (got) {
                        if ((is_suid_lookup && emsg == SSC_MSGID_SUID_EVENT) ||
                            ((is_als || is_prox) && emsg == SSC_MSGID_ATTR_EVENT)) {
                            has_rewrite_candidate = 1;
                        }
                    }
                    break;
                }
                if (!pb_skip_field(ev, (size_t)elen, &epos, ewt))
                    break;
            }
            pos += (size_t)elen;
        } else {
            if (!pb_skip_field(pb, pb_len, &pos, wt))
                return ret;
        }
    }

    if (!has_rewrite_candidate)
        return ret;

    size_t new_cap = (size_t)pb_len + 128;
    uint8_t *new_pb = (uint8_t *)malloc(new_cap);
    if (!new_pb)
        return ret;

    size_t opos = 0;
    int changed = 0;
    pos = 0;
    while (pos < pb_len) {
        size_t fstart = pos;
        uint64_t tag;
        if (!pb_read_varint(pb, pb_len, &pos, &tag)) {
            free(new_pb);
            return ret;
        }
        uint32_t fn = (uint32_t)(tag >> 3);
        uint32_t wt = (uint32_t)(tag & 7U);
        if (fn == 2 && wt == 2) {
            uint64_t elen;
            if (!pb_read_varint(pb, pb_len, &pos, &elen) || elen > pb_len - pos) {
                free(new_pb);
                return ret;
            }
            uint8_t *sub = (uint8_t *)malloc((size_t)elen + 64);
            if (!sub) {
                free(new_pb);
                return ret;
            }
            size_t sub_len = 0;
            if (rewrite_client_event(pb + pos, (size_t)elen, is_suid_lookup, (is_als || is_prox),
                                     sub, (size_t)elen + 64, &sub_len)) {
                int w = pb_write_bytes_field(new_pb, new_cap, &opos, 2, sub, sub_len);
                free(sub);
                if (!w) {
                    free(new_pb);
                    return ret;
                }
                changed = 1;
                pos += (size_t)elen;
                continue;
            }
            free(sub);
            pos += (size_t)elen;
        } else {
            if (!pb_skip_field(pb, pb_len, &pos, wt)) {
                free(new_pb);
                return ret;
            }
        }
        size_t flen = pos - fstart;
        if (opos + flen > new_cap) {
            free(new_pb);
            return ret;
        }
        memcpy(new_pb + opos, pb + fstart, flen);
        opos += flen;
    }

    if (!changed || opos > pb_len) {
        /* Rewritten strings are strictly shorter so opos <= pb_len always holds. */
        free(new_pb);
        return ret;
    }

    /* Pack shorter TLV 0x02 back into caller's recvfrom buffer in-place */
    size_t pre_len = tlv2_off;
    size_t post_off = tlv2_off + 3U + tlv2_len;
    size_t post_len = qend - post_off;
    size_t new_tlv2_len = hdr_sz + opos;
    size_t new_total = pre_len + 3U + new_tlv2_len + post_len;

    uint8_t *tmp_tail = NULL;
    if (post_len > 0) {
        tmp_tail = (uint8_t *)malloc(post_len);
        if (!tmp_tail) {
            free(new_pb);
            return ret;
        }
        memcpy(tmp_tail, pkt + post_off, post_len);
    }

    pkt[pre_len] = 0x02;
    wr_le16(pkt + pre_len + 1, (uint16_t)new_tlv2_len);
    if (hdr_sz == 4U)
        wr_le32(pkt + pre_len + 3, (uint32_t)opos);
    else
        wr_le16(pkt + pre_len + 3, (uint16_t)opos);
    memcpy(pkt + pre_len + 3U + hdr_sz, new_pb, opos);
    if (post_len > 0) {
        memcpy(pkt + pre_len + 3U + hdr_sz + opos, tmp_tail, post_len);
        free(tmp_tail);
    }
    wr_le16(pkt + 5, (uint16_t)(new_total - 7U));
    free(new_pb);
    return (ssize_t)new_total;
}

/* ---------- Interposed socket syscalls ---------- */

ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest_addr, socklen_t addrlen) {
    init_syms();
    if (!real_sendto_fn) {
        errno = ENOSYS;
        return -1;
    }

    if (buf && len >= 7 && is_ssc_addr(dest_addr, addrlen)) {
        uint8_t out[1280];
        size_t out_len = 0;
        if (maybe_rewrite_outgoing_ssc((const uint8_t *)buf, len, out, sizeof(out), &out_len)) {
            ssize_t r = real_sendto_fn(sockfd, out, out_len, flags, dest_addr, addrlen);
            if (r >= 0)
                return (ssize_t)len;
            return r;
        }
    }

    return real_sendto_fn(sockfd, buf, len, flags, dest_addr, addrlen);
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
                 struct sockaddr *src_addr, socklen_t *addrlen) {
    init_syms();
    if (!real_recvfrom_fn) {
        errno = ENOSYS;
        return -1;
    }

    ssize_t ret = real_recvfrom_fn(sockfd, buf, len, flags, src_addr, addrlen);
    if (ret <= 0 || !buf || !src_addr || !addrlen ||
        *addrlen < (socklen_t)sizeof(struct sockaddr_qrtr)) {
        return ret;
    }

    const struct sockaddr_qrtr *sq = (const struct sockaddr_qrtr *)src_addr;
    if (sq->sq_family != AF_QIPCRTR)
        return ret;

    /* Track QRTR service 400 (Snapdragon Sensor Core) discovery */
    if (sq->sq_port == QRTR_PORT_CTRL && ret >= 20) {
        const uint8_t *p = (const uint8_t *)buf;
        uint32_t ctype = rd_le32(p + 0);
        uint32_t svc = rd_le32(p + 4);
        uint32_t node = rd_le32(p + 12);
        uint32_t port = rd_le32(p + 16);
        if (svc == QMI_SVC_SSC) {
            if (ctype == QRTR_TYPE_NEW_SERVER) {
                pthread_mutex_lock(&g_lock);
                g_ssc_node = node;
                g_ssc_port = port;
                g_ssc_known = 1;
                pthread_mutex_unlock(&g_lock);
                fprintf(stderr, "haotian-steinerd: SSC service 400 ready at node=%u port=%u\n",
                        node, port);
            } else if (ctype == QRTR_TYPE_DEL_SERVER) {
                pthread_mutex_lock(&g_lock);
                if (g_ssc_known && g_ssc_node == node && g_ssc_port == port) {
                    g_ssc_known = 0;
                    g_prox_suid_known = 0;
                    g_als_suid_known = 0;
                    g_lux_init = 0;
                }
                pthread_mutex_unlock(&g_lock);
            }
        }
        return ret;
    }

    if (is_ssc_addr(src_addr, *addrlen)) {
        return process_incoming_ssc((uint8_t *)buf, ret);
    }

    return ret;
}

__attribute__((constructor))
static void haotian_steinerd_init(void) {
    init_syms();
    fprintf(stderr, "haotian-steinerd: TCS3720 proximity_hw + ambient_light_cal_strm shim active\n");
}
