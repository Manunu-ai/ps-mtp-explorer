/*
 * PS MTP Explorer Next
 * Copyright (C) 2026 nueex / Manunu-ai
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PSMTP_BG_DAEMON_PROTO_H
#define PSMTP_BG_DAEMON_PROTO_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if __has_include("daemon_build_id.h")
#include "daemon_build_id.h"
#endif
#ifndef PSMTP_DAEMON_BUILD_ID
#define PSMTP_DAEMON_BUILD_ID "dev"
#endif

#define PSMTP_DAEMON_TID "NUEX00003"
#define PSMTP_DAEMON_DIR "/system/vsh/app/NUEX00003"
#define PSMTP_DAEMON_ROLE "psmtp-daemon"
#define PSMTP_DAEMON_PORT 41986u
#define PSMTP_DAEMON_NAME_MAX 256u
#define PSMTP_DAEMON_MODIFIED_MAX 64u
#define PSMTP_DAEMON_PATH_MAX 1024u
#define PSMTP_DAEMON_ERR_MAX 192u
#define PSMTP_DAEMON_QUEUE_MAX 32u

enum {
    PSMTP_DAEMON_STATE_IDLE = 0,
    PSMTP_DAEMON_STATE_STARTING = 1,
    PSMTP_DAEMON_STATE_INSTALLING = 2,
    PSMTP_DAEMON_STATE_COMPLETE = 3,
    PSMTP_DAEMON_STATE_ERROR = 4,
    PSMTP_DAEMON_STATE_CANCELLED = 5
};

typedef struct {
    uint16_t vendor_id, product_id;
    uint32_t storage, parent, handle, size32;
    int extended, boost;
    uint64_t exact_size;
    char name[PSMTP_DAEMON_NAME_MAX];
    char modified[PSMTP_DAEMON_MODIFIED_MAX];
    char path[PSMTP_DAEMON_PATH_MAX];
} psmtp_daemon_install_req;

typedef struct {
    int ok, busy, queued, queue_pos, queue_total, task, app_error;
    uint32_t native_error;
    char error[PSMTP_DAEMON_ERR_MAX];
} psmtp_daemon_reply;

typedef struct {
    int running, build_match, state, task, percent, progress_known, preparing, app_error;
    int queue_pos, queue_total, queue_failed;
    uint32_t native_error;
    uint64_t done, total;
    char build[40], name[PSMTP_DAEMON_NAME_MAX], error[PSMTP_DAEMON_ERR_MAX];
} psmtp_daemon_status_info;

static inline size_t psmtp_daemon_hex_encode(const char *src, char *out, size_t cap) {
    static const char digits[] = "0123456789abcdef";
    size_t i = 0, j = 0;
    if (!out || !cap) return 0;
    if (!src) { out[0] = 0; return 0; }
    while (src[i] && j + 3 <= cap) {
        unsigned char c = (unsigned char)src[i++];
        out[j++] = digits[c >> 4];
        out[j++] = digits[c & 15u];
    }
    out[j] = 0;
    return j;
}

static inline int psmtp_daemon_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static inline int psmtp_daemon_hex_decode(const char *hex, char *out, size_t cap) {
    size_t i = 0, j = 0;
    if (!out || !cap) return -1;
    out[0] = 0;
    if (!hex) return 0;
    while (hex[i]) {
        int hi = psmtp_daemon_hex_nibble(hex[i]);
        int lo = hex[i + 1] ? psmtp_daemon_hex_nibble(hex[i + 1]) : -1;
        if (hi < 0 || lo < 0 || j + 1 >= cap) return -1;
        unsigned char ch = (unsigned char)((hi << 4) | lo);
        if (!ch) return -1;
        out[j++] = (char)ch;
        i += 2;
    }
    out[j] = 0;
    return 0;
}

static inline int psmtp_daemon_kv_value(const char *body, const char *key, char *out, size_t cap) {
    size_t klen = strlen(key);
    const char *p = body;
    if (!body || !out || !cap) return 0;
    while (*p) {
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t len = 0;
            while (v[len] && v[len] != '\r' && v[len] != '\n') ++len;
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = 0;
            return 1;
        }
        while (*p && *p != '\n') ++p;
        if (*p == '\n') ++p;
    }
    out[0] = 0;
    return 0;
}

int psmtp_daemon_stopping(void);
int psmtp_daemon_boost_get(void);
#endif
