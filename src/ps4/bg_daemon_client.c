/*
 * PS MTP Explorer Next - Resident USB Background Daemon Client
 * Copyright (C) 2026 nueex / Manunu-ai
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Uses dynamic libSceNet resolution to stay within the production import allowlist
 * and never calls sceLncUtilKillApp (which can hang on a wedged VSH daemon).
 */
#include "bg_daemon_client.h"
#include "lan_server.h"
#include "monotonic.h"
#include "optional_module.h"
#include "psmtp/mtp.h"
#include "../../third_party/libjbc/libjbc.h"
#include "embedded_daemon.inc"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CLI_SOL_SOCKET 0xffff
#define CLI_SO_NBIO 0x1200
#define CLI_MSG_NOSIGNAL 0x20000
#define CLI_SYSMOD_SYSTEM_SERVICE 0x80000010u

typedef struct {
    void *iov_base;
    size_t iov_len;
} cli_iovec;
typedef char cli_iovec_abi[(sizeof(cli_iovec) == 16 && offsetof(cli_iovec, iov_len) == 8) ? 1 : -1];

typedef struct {
    uint32_t sz;
    uint32_t user_id;
    uint32_t app_opt;
    uint64_t crash_report;
    int check_flag;
} cli_lnc_param;
typedef char cli_lnc_param_abi[(sizeof(cli_lnc_param) == 32 && offsetof(cli_lnc_param, check_flag) == 24) ? 1 : -1];

int32_t sceLncUtilInitialize(void);
uint32_t sceLncUtilLaunchApp(const char *tid, const char *argv[], cli_lnc_param *param);

__asm__("psmtp_nmount_sys:\nmov $378, %rax\nmov %rcx, %r10\nsyscall\njnc 1f\nneg %rax\n1: ret");
extern int64_t psmtp_nmount_sys(void *iov, uint64_t niov, uint64_t flags);

typedef struct {
    int32_t (*init)(void);
    void (*term)(void);
    int32_t (*pool_create)(const char *, int32_t, int32_t);
    void (*pool_destroy)(int32_t);
    int32_t (*socket)(const char *, int32_t, int32_t, int);
    int32_t (*close)(int32_t);
    int32_t (*connect)(int32_t, const OrbisNetSockaddr *, OrbisNetSocklen_t);
    int32_t (*option)(int32_t, int32_t, int32_t, const void *, OrbisNetSocklen_t);
    int32_t (*recv)(int32_t, void *, size_t, int);
    int32_t (*send)(int32_t, const void *, size_t, int);
    int *(*errno_loc)(void);
} cli_net_api;

static int s_lnc_ready;

static uint64_t cli_now_ms(void) {
    struct timespec ts = {0};
    return psmtp_monotonic_time(&ts) ? 0 : (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int cli_net_load(cli_net_api *api) {
    int module;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET)) return -1;
    module = psmtp_optional_module("libSceNet");
#define CLI_NET(field, sym) do { if (psmtp_optional_symbol(module, #sym, &api->field, sizeof(api->field))) return -1; } while (0)
    CLI_NET(init, sceNetInit);
    CLI_NET(term, sceNetTerm);
    CLI_NET(pool_create, sceNetPoolCreate);
    CLI_NET(pool_destroy, sceNetPoolDestroy);
    CLI_NET(socket, sceNetSocket);
    CLI_NET(close, sceNetSocketClose);
    CLI_NET(connect, sceNetConnect);
    CLI_NET(option, sceNetSetsockopt);
    CLI_NET(recv, sceNetRecv);
    CLI_NET(send, sceNetSend);
#undef CLI_NET
    (void)psmtp_optional_symbol(module, "sceNetErrnoLoc", &api->errno_loc, sizeof(api->errno_loc));
    return 0;
}

static int cli_net_err(const cli_net_api *net, int32_t rc) {
    uint32_t u = (uint32_t)rc;
    if ((u & UINT32_C(0xffffff00)) == UINT32_C(0x80410100)) return (int)(u & 0xffu);
    if (rc == -1 && net->errno_loc && net->errno_loc()) return *net->errno_loc();
    return 0;
}

static int cli_http(const char *method, const char *path, const char *body,
                    char *resp_body, size_t resp_cap, int *out_status,
                    unsigned connect_timeout_ms, unsigned io_timeout_ms) {
    cli_net_api net;
    uint8_t addr[16];
    int pool = -1, fd = -1, on = 1, rc = -1, http_status = 0;
    char req[4096], raw[4096];
    size_t blen = body ? strlen(body) : 0, at = 0, got = 0;
    int rlen;
    if (out_status) *out_status = 0;
    if (resp_body && resp_cap) resp_body[0] = 0;
    memset(&net, 0, sizeof(net));
    rlen = snprintf(req, sizeof(req),
                    "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                    method, path, blen, body ? body : "");
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) return -1;
    if (cli_net_load(&net) || psmtp_lan_net_acquire(net.init)) return -1;
    pool = net.pool_create("psmtp-bg-cli", 65536, 0);
    if (pool < 0) goto out_net;
    fd = net.socket("psmtp-bg-cli", 2, 1, 0);
    if (fd < 0) goto out_pool;
    (void)net.option(fd, CLI_SOL_SOCKET, CLI_SO_NBIO, &on, sizeof(on));
    memset(addr, 0, sizeof(addr));
    addr[0] = 16; addr[1] = 2;
    addr[2] = (uint8_t)(PSMTP_DAEMON_PORT >> 8);
    addr[3] = (uint8_t)PSMTP_DAEMON_PORT;
    addr[4] = 127; addr[7] = 1;
    (void)net.connect(fd, (const OrbisNetSockaddr *)addr, sizeof(addr));
    uint64_t deadline = cli_now_ms() + connect_timeout_ms;
    while (at < (size_t)rlen) {
        int32_t sent = net.send(fd, req + at, (size_t)rlen - at, CLI_MSG_NOSIGNAL);
        if (sent > 0) {
            at += (size_t)sent;
            deadline = cli_now_ms() + io_timeout_ms;
            continue;
        }
        int err = cli_net_err(&net, sent);
        if (sent == 0 || (err != 35 && err != 36 && err != 37 && err != 4 && err != 55 && err != 57 && err != 0)) {
            goto out_fd;
        }
        if (cli_now_ms() >= deadline) goto out_fd;
        sceKernelUsleep(5000u);
    }
    deadline = cli_now_ms() + io_timeout_ms;
    while (got + 1 < sizeof(raw)) {
        int32_t n = net.recv(fd, raw + got, sizeof(raw) - 1 - got, 0);
        if (n > 0) { got += (size_t)n; raw[got] = 0; continue; }
        if (n == 0) break;
        int err = cli_net_err(&net, n);
        if (err != 35 && err != 4 && err != 0) break;
        if (cli_now_ms() >= deadline) goto out_fd;
        sceKernelUsleep(10000u);
    }
    if (got < 12 || strncmp(raw, "HTTP/1.", 7) != 0) goto out_fd;
    http_status = (raw[9] - '0') * 100 + (raw[10] - '0') * 10 + (raw[11] - '0');
    if (out_status) *out_status = http_status;
    if (resp_body && resp_cap) {
        char *sep = strstr(raw, "\r\n\r\n");
        if (sep) {
            size_t len = strlen(sep + 4);
            if (len >= resp_cap) len = resp_cap - 1;
            memcpy(resp_body, sep + 4, len);
            resp_body[len] = 0;
        }
    }
    rc = 0;
out_fd:
    (void)net.close(fd);
out_pool:
    net.pool_destroy(pool);
out_net:
    psmtp_lan_net_release(net.term);
    return rc;
}

static uint64_t cli_parse_u64(const char *s) {
    uint64_t v = 0;
    if (!s) return 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint64_t)(*s - '0');
        ++s;
    }
    return v;
}

static uint32_t cli_parse_hex32(const char *s) {
    uint32_t v = 0;
    if (!s) return 0;
    while (*s) {
        int d = psmtp_daemon_hex_nibble(*s++);
        if (d < 0) break;
        v = (v << 4) | (uint32_t)d;
    }
    return v;
}

static int cli_parse_i32(const char *s) {
    int neg = 0, v = 0;
    if (!s) return 0;
    if (*s == '-') { neg = 1; ++s; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

int psmtp_daemon_status(psmtp_daemon_status_info *out, FILE *log) {
    char body[1024], tmp[PSMTP_DAEMON_NAME_MAX * 2u + 4u];
    int status = 0;
    (void)log;
    memset(out, 0, sizeof(*out));
    out->task = -1;
    if (cli_http("GET", "/status", NULL, body, sizeof(body), &status, 250u, 500u) || status != 200) return -1;
    if (!psmtp_daemon_kv_value(body, "role", tmp, sizeof(tmp)) || strcmp(tmp, PSMTP_DAEMON_ROLE) != 0) return -1;
    out->running = 1;
    if (psmtp_daemon_kv_value(body, "build", out->build, sizeof(out->build))) {
        out->build_match = (strcmp(out->build, PSMTP_DAEMON_BUILD_ID) == 0);
    }
    if (psmtp_daemon_kv_value(body, "state", tmp, sizeof(tmp))) out->state = cli_parse_i32(tmp);
    if (psmtp_daemon_kv_value(body, "task", tmp, sizeof(tmp))) out->task = cli_parse_i32(tmp);
    if (psmtp_daemon_kv_value(body, "percent", tmp, sizeof(tmp))) out->percent = cli_parse_i32(tmp);
    if (psmtp_daemon_kv_value(body, "known", tmp, sizeof(tmp))) out->progress_known = cli_parse_i32(tmp) != 0;
    if (psmtp_daemon_kv_value(body, "preparing", tmp, sizeof(tmp))) out->preparing = cli_parse_i32(tmp) != 0;
    if (psmtp_daemon_kv_value(body, "done", tmp, sizeof(tmp))) out->done = cli_parse_u64(tmp);
    if (psmtp_daemon_kv_value(body, "total", tmp, sizeof(tmp))) out->total = cli_parse_u64(tmp);
    if (psmtp_daemon_kv_value(body, "app_error", tmp, sizeof(tmp))) out->app_error = cli_parse_i32(tmp);
    if (psmtp_daemon_kv_value(body, "native_error", tmp, sizeof(tmp))) out->native_error = cli_parse_hex32(tmp);
    if (psmtp_daemon_kv_value(body, "name", tmp, sizeof(tmp))) (void)psmtp_daemon_hex_decode(tmp, out->name, sizeof(out->name));
    if (psmtp_daemon_kv_value(body, "error", tmp, sizeof(tmp))) (void)psmtp_daemon_hex_decode(tmp, out->error, sizeof(out->error));
    return 0;
}

static void iov_add(cli_iovec *iov, int *n, const char *k, const char *v) {
    iov[*n].iov_base = (void *)k;
    iov[*n].iov_len = strlen(k) + 1u;
    ++(*n);
    iov[*n].iov_base = (void *)v;
    iov[*n].iov_len = v ? strlen(v) + 1u : 0;
    ++(*n);
}

static int remount_system(int rw) {
    cli_iovec iov[24];
    int n = 0;
    iov_add(iov, &n, "fstype", "exfatfs");
    iov_add(iov, &n, "fspath", "/system");
    iov_add(iov, &n, "from", "/dev/da0x4.crypt");
    iov_add(iov, &n, "large", "yes");
    iov_add(iov, &n, "timezone", "static");
    iov_add(iov, &n, "async", "");
    iov_add(iov, &n, "ignoreacl", "");
    iov_add(iov, &n, "dirmask", "511");
    iov_add(iov, &n, "mask", "511");
    uint64_t flags = UINT64_C(0x10000) | (rw ? UINT64_C(0) : UINT64_C(1));
    return (int)psmtp_nmount_sys(iov, (uint64_t)n, flags);
}

static int64_t file_size_of(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int64_t sz;
    if (fd < 0) return -1;
    sz = (int64_t)lseek(fd, 0, SEEK_END);
    (void)close(fd);
    return sz;
}

static ssize_t read_exact_up_to(int fd, uint8_t *buf, size_t cap) {
    size_t total = 0;
    while (total < cap) {
        ssize_t n = read(fd, buf + total, cap - total);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static int file_equals_buf(const char *path, const uint8_t *data, size_t len) {
    int64_t sz = file_size_of(path);
    int fd, eq = 1;
    uint8_t *buf;
    size_t off = 0;
    if (sz < 0 || (uint64_t)sz != (uint64_t)len) return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    buf = malloc(65536u);
    if (fd < 0 || !buf) eq = 0;
    while (eq && off < len) {
        size_t chunk = len - off;
        if (chunk > 65536u) chunk = 65536u;
        ssize_t got = read_exact_up_to(fd, buf, chunk);
        if (got <= 0 || (size_t)got != chunk || memcmp(buf, data + off, chunk) != 0) {
            eq = 0;
            break;
        }
        off += chunk;
    }
    if (fd >= 0) (void)close(fd);
    free(buf);
    return eq;
}

static int write_buf_raw(const char *dst, const uint8_t *data, size_t len) {
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0777);
    int ok = -1;
    size_t off = 0;
    if (out < 0) return -1;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 262144u) chunk = 262144u;
        ssize_t w = write(out, data + off, chunk);
        if (w < 0) { if (errno == EINTR) continue; goto done; }
        if (w == 0) { errno = EIO; goto done; }
        off += (size_t)w;
    }
    if (fsync(out)) goto done;
    ok = 0;
done:
    if (close(out)) ok = -1;
    return ok;
}

static int put_buf_atomic(const uint8_t *data, size_t len, const char *dst) {
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s.new", dst);
    if (write_buf_raw(tmp, data, len)) return -1;
    (void)unlink(dst);
    if (!rename(tmp, dst)) return 0;
    int rc = write_buf_raw(dst, data, len);
    (void)unlink(tmp);
    return rc;
}

static int copy_file_raw(const char *src, const char *dst) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    int out = -1, ok = -1;
    uint8_t *buf = malloc(262144u);
    if (in < 0 || !buf) goto done;
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0777);
    if (out < 0) goto done;
    for (;;) {
        ssize_t n = read(in, buf, 262144u);
        if (n < 0) { if (errno == EINTR) continue; goto done; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) { if (errno == EINTR) continue; goto done; }
            off += w;
        }
    }
    if (fsync(out)) goto done;
    ok = 0;
done:
    if (out >= 0 && close(out)) ok = -1;
    if (in >= 0) (void)close(in);
    free(buf);
    return ok;
}

static int lnc_launch_daemon(void) {
    cli_lnc_param p;
    if (!s_lnc_ready) {
        (void)sceSysmoduleLoadModuleInternal(CLI_SYSMOD_SYSTEM_SERVICE);
        (void)sceLncUtilInitialize();
        s_lnc_ready = 1;
    }
    memset(&p, 0, sizeof(p));
    p.sz = sizeof(p);
    p.user_id = UINT32_MAX;
    p.check_flag = 2; /* SkipSystemUpdateCheck */
    return (int)sceLncUtilLaunchApp(PSMTP_DAEMON_TID, NULL, &p);
}

static int wait_daemon(int want_up, unsigned ms) {
    psmtp_daemon_status_info st;
    unsigned elapsed;
    for (elapsed = 0; elapsed < ms; elapsed += 250u) {
        (void)psmtp_daemon_status(&st, NULL);
        if (want_up ? (st.running && st.build_match) : !st.running) return 1;
        sceKernelUsleep(250000u);
    }
    return 0;
}

int psmtp_daemon_ensure(FILE *log, char *err_out, size_t err_cap) {
    psmtp_daemon_status_info st;
    int attempt, last_launch = 0;
    (void)log;
    if (err_out && err_cap) err_out[0] = 0;
    (void)psmtp_daemon_status(&st, log);
    if (st.running && st.build_match) {
        return (st.state == PSMTP_DAEMON_STATE_STARTING || st.state == PSMTP_DAEMON_STATE_INSTALLING) ? 2 : 1;
    }
    if (st.running && !st.build_match) {
        if (st.state == PSMTP_DAEMON_STATE_STARTING || st.state == PSMTP_DAEMON_STATE_INSTALLING) return 2;
        (void)cli_http("POST", "/quit", "", NULL, 0, NULL, 500u, 1000u);
        (void)wait_daemon(0, 8000u);
    }
    if (!file_equals_buf(PSMTP_DAEMON_DIR "/eboot.bin", psmtp_embedded_daemon, psmtp_embedded_daemon_len) ||
        file_size_of(PSMTP_DAEMON_DIR "/sce_sys/param.sfo") <= 0) {
        jbc_cred saved, root;
        int elevated = 0, mnt_rc = 0, ok = 0, copy_err = 0, sfo_err = 0;
        memset(&saved, 0, sizeof(saved));
        if (jbc_get_cred(&saved)) {
            if (err_out && err_cap) snprintf(err_out, err_cap, "jbc_get_cred failed (uid=%u)", (unsigned)getuid());
            return 0;
        }
        if (saved.uid != 0) {
            root = saved;
            root.uid = root.ruid = root.svuid = root.rgid = root.svgid = 0;
            if (jbc_set_cred(&root)) {
                if (err_out && err_cap) snprintf(err_out, err_cap, "jbc_set_cred(root) failed (uid=%u)", (unsigned)saved.uid);
                return 0;
            }
            elevated = 1;
        }
        mnt_rc = remount_system(1);
        if (!mnt_rc) {
            (void)mkdir(PSMTP_DAEMON_DIR, 0777);
            (void)mkdir(PSMTP_DAEMON_DIR "/sce_sys", 0777);
            errno = 0;
            ok = !put_buf_atomic(psmtp_embedded_daemon, psmtp_embedded_daemon_len, PSMTP_DAEMON_DIR "/eboot.bin");
            if (!ok) copy_err = errno;
            if (file_size_of(PSMTP_DAEMON_DIR "/sce_sys/param.sfo") <= 0) {
                errno = 0;
                if (copy_file_raw("/system/vsh/app/NPXS21007/sce_sys/param.sfo",
                                  PSMTP_DAEMON_DIR "/sce_sys/param.sfo")) {
                    sfo_err = errno;
                    ok = 0;
                }
            }
            (void)remount_system(0);
        }
        if (elevated) (void)jbc_set_cred(&saved);
        if (mnt_rc) {
            if (err_out && err_cap) snprintf(err_out, err_cap, "remount /system rw failed (rc=%d, uid=%u)", mnt_rc, (unsigned)saved.uid);
            return 0;
        }
        if (!ok) {
            if (err_out && err_cap) snprintf(err_out, err_cap, "copy daemon failed (eboot_errno=%d sfo_errno=%d)", copy_err, sfo_err);
            return 0;
        }
    }
    for (attempt = 0; attempt < 2; ++attempt) {
        last_launch = lnc_launch_daemon();
        if (wait_daemon(1, 10000u)) return 1;
    }
    if (err_out && err_cap) snprintf(err_out, err_cap, "daemon launch timeout (lnc=0x%08x)", (unsigned)last_launch);
    return 0;
}

int psmtp_daemon_start_install(const psmtp_daemon_install_req *req, psmtp_daemon_reply *reply, FILE *log) {
    char name_hex[PSMTP_DAEMON_NAME_MAX * 2u + 2u];
    char mod_hex[PSMTP_DAEMON_MODIFIED_MAX * 2u + 2u];
    char path_hex[PSMTP_DAEMON_PATH_MAX * 2u + 2u];
    char body[3584], resp[512], tmp[PSMTP_DAEMON_ERR_MAX * 2u + 4u];
    int status = 0, n;
    (void)log;
    memset(reply, 0, sizeof(*reply));
    reply->task = -1;
    (void)psmtp_daemon_hex_encode(req->name, name_hex, sizeof(name_hex));
    (void)psmtp_daemon_hex_encode(req->modified, mod_hex, sizeof(mod_hex));
    (void)psmtp_daemon_hex_encode(req->path, path_hex, sizeof(path_hex));
    n = snprintf(body, sizeof(body),
                 "vid=%u\npid=%u\nstorage=%" PRIu32 "\nparent=%" PRIu32 "\nhandle=%" PRIu32 "\n"
                 "size32=%" PRIu32 "\nexact_size=%" PRIu64 "\nextended=%d\nboost=%d\n"
                 "name=%s\nmodified=%s\npath=%s\n",
                 (unsigned)req->vendor_id, (unsigned)req->product_id, req->storage, req->parent,
                 req->handle, req->size32, req->exact_size, req->extended != 0, req->boost != 0,
                 name_hex, mod_hex, path_hex);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        reply->app_error = MTP_LIMIT;
        snprintf(reply->error, sizeof(reply->error), "Install request path too long");
        return -1;
    }
    if (cli_http("POST", "/install", body, resp, sizeof(resp), &status, 2000u, 32000u)) {
        reply->app_error = MTP_IO;
        snprintf(reply->error, sizeof(reply->error), "Daemon did not respond");
        return -1;
    }
    if (psmtp_daemon_kv_value(resp, "ok", tmp, sizeof(tmp))) reply->ok = cli_parse_i32(tmp) != 0;
    if (psmtp_daemon_kv_value(resp, "busy", tmp, sizeof(tmp))) reply->busy = cli_parse_i32(tmp) != 0;
    if (psmtp_daemon_kv_value(resp, "task", tmp, sizeof(tmp))) reply->task = cli_parse_i32(tmp);
    if (psmtp_daemon_kv_value(resp, "app_error", tmp, sizeof(tmp))) reply->app_error = cli_parse_i32(tmp);
    if (psmtp_daemon_kv_value(resp, "native_error", tmp, sizeof(tmp))) reply->native_error = cli_parse_hex32(tmp);
    if (psmtp_daemon_kv_value(resp, "error", tmp, sizeof(tmp)))
        (void)psmtp_daemon_hex_decode(tmp, reply->error, sizeof(reply->error));
    return (status == 200 && reply->ok) ? 0 : -1;
}

int psmtp_daemon_stop(FILE *log) {
    int status = 0;
    (void)log;
    if (cli_http("POST", "/stop", "", NULL, 0, &status, 500u, 1500u)) return -1;
    return status == 200 ? 0 : -1;
}
