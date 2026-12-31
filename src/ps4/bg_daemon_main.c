/*
 * PS MTP Explorer Next - Resident USB Background Daemon (NUEX00003)
 * Copyright (C) 2026 nueex / Manunu-ai
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Keeps direct USB MTP -> loopback HTTP -> BGFT package installs alive across
 * app closure and gameplay without staging an extra PKG copy on /data.
 */
#include "bg_daemon_proto.h"
#include "lan_server.h"
#include "lifecycle.h"
#include "monotonic.h"
#include "native_sync.h"
#include "notify.h"
#include "optional_module.h"
#include "package_install.h"
#include "psmtp/diagnostic.h"
#include "psmtp/navigator.h"
#include "psmtp/ui_format.h"
#include <fcntl.h>
#include <inttypes.h>
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BG_SYSMOD_SYSTEM_SERVICE 0x80000010u
#define BG_SYSMOD_USER_SERVICE   0x80000011u
#define BG_SOL_SOCKET 0xffff
#define BG_SO_REUSEADDR 4
#define BG_SO_NBIO 0x1200
#define BG_MSG_NOSIGNAL 0x20000
#define BG_IPC_MAX_REQ 4096u
#define BG_IPC_MAX_RESP 2048u

int32_t sceSystemServiceRegisterDaemon(void);
int32_t sceSystemServiceLoadExec(const char *path, const char *argv[]);

typedef struct {
    int32_t (*init)(void);
    void (*term)(void);
    int32_t (*pool_create)(const char *, int32_t, int32_t);
    void (*pool_destroy)(int32_t);
    int32_t (*socket)(const char *, int32_t, int32_t, int);
    int32_t (*close)(int32_t);
    int32_t (*bind)(int32_t, const OrbisNetSockaddr *, OrbisNetSocklen_t);
    int32_t (*listen)(int32_t, int);
    int32_t (*accept)(int32_t, OrbisNetSockaddr *, OrbisNetSocklen_t *);
    int32_t (*option)(int32_t, int32_t, int32_t, const void *, OrbisNetSocklen_t);
    int32_t (*recv)(int32_t, void *, size_t, int);
    int32_t (*send)(int32_t, const void *, size_t, int);
} bg_net_api;

static struct {
    psmtp_sync lock;
    int state, task, percent, progress_known, preparing, app_error;
    uint32_t native_error;
    uint64_t done, total;
    char name[PSMTP_DAEMON_NAME_MAX];
    char error[PSMTP_DAEMON_ERR_MAX];
    int start_done, start_ok, browse_entered;
    int need_reconnect, fatal_stop;
    unsigned q_head, q_count, q_total, q_pos, q_failed;
    psmtp_daemon_install_req req;
    psmtp_daemon_install_req queue[PSMTP_DAEMON_QUEUE_MAX];
    OrbisPthread worker;
    int worker_started;
} g_job;

static int g_stop;
static int g_quit;
static int g_boost;

int psmtp_daemon_stopping(void) {
    return __atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) || __atomic_load_n(&g_quit, __ATOMIC_ACQUIRE);
}

int psmtp_daemon_boost_get(void) {
    return __atomic_load_n(&g_boost, __ATOMIC_ACQUIRE);
}

static uint64_t bg_now_ms(void) {
    struct timespec ts = {0};
    return psmtp_monotonic_time(&ts) ? 0 : (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void bg_queue_log(unsigned pos, unsigned total, const char *step, int rc, uint32_t nat, int pct, int close_rc, const char *extra) {
    char line[256];
    int fd, n;
    (void)mkdir("/data/psmtp-next", 0755);
    fd = open("/data/psmtp-next/daemon-queue.txt", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0) return;
    n = snprintf(line, sizeof(line), "%u/%u step=%s rc=%d nat=0x%08" PRIx32 " pct=%d close=%d %s\n",
                 pos, total, step ? step : "?", rc, nat, pct, close_rc, extra ? extra : "");
    if (n > 0) {
        size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1u;
        (void)write(fd, line, len);
    }
    (void)close(fd);
}

static void bg_set_error_locked(int app_err, uint32_t native_err, const char *msg) {
    g_job.app_error = app_err;
    g_job.native_error = native_err;
    snprintf(g_job.error, sizeof(g_job.error), "%s", msg ? msg : "");
}

static void bg_signal_start(int ok, int task, int app_err, uint32_t native_err, const char *msg) {
    if (psmtp_sync_lock(&g_job.lock)) return;
    if (!g_job.start_done) {
        g_job.start_done = 1;
        g_job.start_ok = ok;
        g_job.task = task;
        if (!ok) {
            g_job.state = PSMTP_DAEMON_STATE_ERROR;
            bg_set_error_locked(app_err, native_err, msg);
        } else {
            g_job.state = PSMTP_DAEMON_STATE_INSTALLING;
            g_job.error[0] = 0;
        }
        psmtp_sync_signal_locked(&g_job.lock);
    }
    psmtp_sync_unlock(&g_job.lock);
}

static int daemon_control(void *user, int *pause, unsigned *epoch) {
    (void)user;
    *pause = 0;
    *epoch = 0;
    return psmtp_daemon_stopping() ? MTP_CANCELLED : 0;
}

static void bg_devices(void *unused, const psmtp_ps4_candidate *list, size_t count) {
    (void)unused;
    (void)list;
    (void)count;
}

static int bg_choose_device(void *unused, const psmtp_ps4_candidate *list, size_t count) {
    size_t i;
    int first_mtp = -1;
    unsigned mtp_count = 0;
    (void)unused;
    for (i = 0; i < count; ++i) {
        if (!list[i].mtp) continue;
        ++mtp_count;
        if (first_mtp < 0) first_mtp = (int)i;
        if (g_job.req.vendor_id &&
            list[i].vendor_id == g_job.req.vendor_id &&
            list[i].product_id == g_job.req.product_id) {
            return (int)i;
        }
    }
    if (!g_job.req.vendor_id && mtp_count == 1u) return first_mtp;
    return -1;
}

static int object_exact_size(mtp_client *client, uint32_t handle, const mtp_object_info *info, uint64_t *out) {
    if (info->size32 == UINT32_MAX || g_job.req.extended) {
        uint64_t sz = 0;
        int rc = mtp_get_object_size(client, handle, &sz);
        if (!rc) {
            *out = sz;
            return 0;
        }
        if (info->size32 == UINT32_MAX) return rc;
    }
    *out = (uint64_t)info->size32;
    return 0;
}

static int search_path_in_storage(mtp_client *client, uint32_t storage, const char *rel_path,
                                  uint32_t *out_handle, mtp_object_info *out_info) {
    uint32_t *ids = malloc(MTP_MAX_ITEMS * sizeof(*ids));
    mtp_object_info *info = malloc(sizeof(*info));
    uint32_t parent = MTP_ROOT;
    const char *cursor = rel_path;
    int rc = MTP_DISCONNECTED;
    if (!ids || !info) {
        free(ids);
        free(info);
        return MTP_MEMORY;
    }
    while (*cursor == '/') ++cursor;
    while (*cursor) {
        char seg[PSMTP_DAEMON_NAME_MAX];
        size_t slen = 0, count = 0, i;
        int is_leaf = 0;
        uint32_t next_handle = 0;
        while (cursor[slen] && cursor[slen] != '/') ++slen;
        if (!slen || slen >= sizeof(seg)) { rc = MTP_LIMIT; break; }
        memcpy(seg, cursor, slen);
        seg[slen] = 0;
        cursor += slen;
        while (*cursor == '/') ++cursor;
        is_leaf = (*cursor == 0);
        rc = mtp_get_handles(client, storage, parent, ids, MTP_MAX_ITEMS, &count);
        if (rc) break;
        rc = MTP_DISCONNECTED;
        for (i = 0; i < count; ++i) {
            if (mtp_get_object_info(client, ids[i], info)) continue;
            if (strcmp(info->name, seg) != 0) continue;
            if (is_leaf) {
                uint64_t sz = 0;
                if (mtp_is_folder(info)) continue;
                if (object_exact_size(client, ids[i], info, &sz)) continue;
                if (sz != g_job.req.exact_size) continue;
                *out_handle = ids[i];
                *out_info = *info;
                free(ids);
                free(info);
                return 0;
            }
            if (!mtp_is_folder(info)) continue;
            next_handle = ids[i];
            break;
        }
        if (!next_handle) break;
        parent = next_handle;
    }
    free(ids);
    free(info);
    return rc ? rc : MTP_DISCONNECTED;
}

static int resolve_phone_pkg(mtp_client *client, psmtp_op_ref *ref) {
    mtp_object_info *info = malloc(sizeof(*info));
    uint32_t storages[MTP_MAX_STORAGES];
    size_t sc = 0, i;
    uint32_t found = 0;
    uint64_t sz = 0;
    int rc;
    if (!info) return MTP_MEMORY;
    memset(ref, 0, sizeof(*ref));
    /* Fast path: handle unchanged across reopen. */
    if (g_job.req.handle &&
        !mtp_get_object_info(client, g_job.req.handle, info) &&
        !mtp_is_folder(info) &&
        strcmp(info->name, g_job.req.name) == 0 &&
        !object_exact_size(client, g_job.req.handle, info, &sz) &&
        sz == g_job.req.exact_size) {
        if (!g_job.req.modified[0] || strcmp(info->modified, g_job.req.modified) == 0) {
            found = g_job.req.handle;
        }
    }
    /* Fallback: walk path segments across storages when Android reassigns handles. */
    if (!found && g_job.req.path[0]) {
        rc = mtp_get_storage_ids(client, storages, MTP_MAX_STORAGES, &sc);
        if (!rc) {
            if (g_job.req.storage &&
                !search_path_in_storage(client, g_job.req.storage, g_job.req.path, &found, info)) {
                /* Matched preferred storage. */
            } else {
                for (i = 0; i < sc; ++i) {
                    if (storages[i] == g_job.req.storage) continue;
                    if (!search_path_in_storage(client, storages[i], g_job.req.path, &found, info)) break;
                }
            }
        }
    }
    if (!found) {
        free(info);
        return MTP_DISCONNECTED;
    }
    ref->location.kind = PSMTP_LOCATION_PHONE;
    ref->location.vendor_id = g_job.req.vendor_id;
    ref->location.product_id = g_job.req.product_id;
    snprintf(ref->location.label, sizeof(ref->location.label), "%s", "USB Phone");
    ref->handle = found;
    ref->info = *info;
    snprintf(ref->name, sizeof(ref->name), "%s", info->name);
    ref->folder = 0;
    free(info);
    return 0;
}

static int bg_pop_next_locked(void) {
    if (!g_job.q_count) return 0;
    g_job.req = g_job.queue[g_job.q_head];
    g_job.q_head = (g_job.q_head + 1u) % PSMTP_DAEMON_QUEUE_MAX;
    --g_job.q_count;
    ++g_job.q_pos;
    g_job.task = -1;
    g_job.percent = 0;
    g_job.progress_known = 0;
    g_job.preparing = 0;
    g_job.done = 0;
    g_job.total = g_job.req.exact_size;
    g_job.app_error = 0;
    g_job.native_error = 0;
    g_job.error[0] = 0;
    snprintf(g_job.name, sizeof(g_job.name), "%s", g_job.req.name);
    __atomic_store_n(&g_boost, g_job.req.boost != 0, __ATOMIC_RELEASE);
    return 1;
}

static int bg_browse(void *unused, mtp_client *client, FILE *out) {
    mtp_device_info *device;
    int rc, close_rc = 0, first_item = 1;
    char last_fail_msg[PSMTP_DAEMON_ERR_MAX];
    last_fail_msg[0] = 0;
    (void)unused;
    if (!psmtp_sync_lock(&g_job.lock)) {
        first_item = !g_job.start_done;
        psmtp_sync_unlock(&g_job.lock);
    }
    __atomic_store_n(&g_job.browse_entered, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_job.need_reconnect, 0, __ATOMIC_RELEASE);
    device = malloc(sizeof(*device));
    if (!device) {
        bg_signal_start(0, -1, MTP_MEMORY, 0, "Out of memory opening MTP");
        return MTP_MEMORY;
    }
    rc = mtp_get_device_info(client, device);
    free(device);
    if (rc) {
        char emsg[PSMTP_DAEMON_ERR_MAX];
        snprintf(emsg, sizeof(emsg), "MTP GetDeviceInfo failed (%d, op=%04x resp=%04x)", rc, client->last_op, client->response);
        bg_signal_start(0, -1, rc, 0, emsg);
        return rc;
    }
    rc = mtp_open_session(client, 1);
    if (rc) {
        char emsg[PSMTP_DAEMON_ERR_MAX];
        snprintf(emsg, sizeof(emsg), "MTP OpenSession failed (%d, resp=%04x)", rc, client->response);
        bg_signal_start(0, -1, rc, 0, emsg);
        return rc;
    }
    for (;;) {
        psmtp_op_ref ref;
        psmtp_pkg_info pkg_info;
        psmtp_install_session *session = NULL;
        psmtp_install_report report;
        uint32_t native_err = 0;
        int last_percent = 0, install_complete = 0, fatal_err = 0;
        const char *last_step = "progress";
        unsigned cur_pos = 1, cur_total = 1;
        char emsg[PSMTP_DAEMON_ERR_MAX];
        emsg[0] = 0;
        memset(&pkg_info, 0, sizeof(pkg_info));
        memset(&report, 0, sizeof(report));
        if (!psmtp_sync_lock(&g_job.lock)) {
            cur_pos = g_job.q_pos ? g_job.q_pos : 1u;
            cur_total = g_job.q_total ? g_job.q_total : 1u;
            psmtp_sync_unlock(&g_job.lock);
        }
        rc = resolve_phone_pkg(client, &ref);
        if (rc) {
            last_step = "resolve";
            snprintf(emsg, sizeof(emsg), "PKG not found on USB phone (h=%u op=%04x resp=%04x)", (unsigned)g_job.req.handle, client->last_op, client->response);
            goto item_setup_failed;
        }
        rc = psmtp_install_prepare(&session, &ref, client, &pkg_info, out);
        if (rc) {
            last_step = "inspect";
            snprintf(emsg, sizeof(emsg), "PKG inspect failed (%d)", rc);
            goto item_setup_failed;
        }
        if (!psmtp_install_can_phone_direct(session)) {
            (void)psmtp_install_close_session(&session, 0, &native_err);
            rc = MTP_UNSUPPORTED;
            last_step = "direct";
            snprintf(emsg, sizeof(emsg), "Phone lacks MTP partial reads");
            goto item_setup_failed;
        }
        rc = psmtp_install_phone_direct(session, daemon_control, NULL);
        if (rc) {
            (void)psmtp_install_close_session(&session, 0, &native_err);
            last_step = "direct";
            snprintf(emsg, sizeof(emsg), "Direct transport setup failed (%d)", rc);
            goto item_setup_failed;
        }
        rc = psmtp_install_begin(session, 1);
        if (rc) {
            psmtp_install_failure fail;
            psmtp_install_get_failure(session, rc, &fail);
            native_err = fail.native_error ? fail.native_error : psmtp_install_native_error(session);
            (void)psmtp_install_close_session(&session, 1, &native_err);
            last_step = psmtp_install_step_name(fail.step);
            snprintf(emsg, sizeof(emsg), "%s p=%d %s", last_step, fail.patch, psmtp_install_daemon_diag());
            goto item_setup_failed;
        }
        if (!psmtp_install_poll(session, &report)) {
            if (!psmtp_sync_lock(&g_job.lock)) {
                g_job.done = report.done;
                g_job.total = report.total ? report.total : pkg_info.size;
                g_job.percent = report.percent;
                g_job.progress_known = report.progress_known;
                g_job.preparing = report.preparing;
                psmtp_sync_unlock(&g_job.lock);
            }
        }
        if (first_item) {
            bg_signal_start(1, report.task, 0, 0, "");
            first_item = 0;
        }
        if (!psmtp_sync_lock(&g_job.lock)) {
            cur_pos = g_job.q_pos ? g_job.q_pos : 1u;
            cur_total = g_job.q_total ? g_job.q_total : 1u;
            psmtp_sync_unlock(&g_job.lock);
        }
        if (cur_total > 1u) {
            char smsg[128];
            snprintf(smsg, sizeof(smsg), "USB BG queue %u/%u started. Close PSMTP to play.", cur_pos, cur_total);
            (void)psmtp_notify(smsg, out);
        } else {
            (void)psmtp_notify("USB background install started. Close PSMTP to play.", out);
        }
        for (;;) {
            if (psmtp_daemon_stopping()) { rc = MTP_CANCELLED; break; }
            rc = psmtp_install_poll(session, &report);
            if (rc) {
                native_err = report.native_error ? report.native_error : psmtp_install_native_error(session);
                if (report.failure.step || report.failure.native_error || report.failure.app_error)
                    last_step = psmtp_install_step_name(report.failure.step);
                else if (report.source_error)
                    last_step = "usb";
                if (report.percent > last_percent) last_percent = report.percent;
                break;
            }
            if (report.progress_known) last_percent = report.percent;
            if (!psmtp_sync_lock(&g_job.lock)) {
                g_job.done = report.done;
                g_job.total = report.total ? report.total : pkg_info.size;
                g_job.percent = report.percent;
                g_job.progress_known = report.progress_known;
                g_job.preparing = report.preparing;
                g_job.task = report.task;
                psmtp_sync_unlock(&g_job.lock);
            }
            if (report.complete) { install_complete = 1; break; }
            sceKernelUsleep((report.percent >= 95 || (report.total && report.done >= report.total)) ? 250000u : 1000000u);
        }
        close_rc = psmtp_install_close_session(&session, !install_complete, &native_err);
        /* If bridge teardown timed out, retry briefly so client hooks are fully
         * released before the next queued item tries to open a new HTTP bridge. */
        for (int tries = 0; close_rc == MTP_TIMEOUT && session && tries < 4; ++tries) {
            sceKernelUsleep(500000u);
            close_rc = psmtp_install_close_session(&session, !install_complete, &native_err);
        }
        /* A slow/timed-out HTTP bridge teardown after BGFT reported 100% complete
         * must never turn a finished installation into a failure. */
        if (!install_complete && !rc && close_rc) {
            rc = close_rc;
            last_step = "close";
        }
        if (!install_complete) {
            snprintf(emsg, sizeof(emsg), "%s rc=%d nat=0x%08x %d%%", last_step, rc, native_err, last_percent);
        }
    item_setup_failed:
        bg_queue_log(cur_pos, cur_total, install_complete ? "ok" : last_step,
                     install_complete ? 0 : rc, native_err, install_complete ? 100 : last_percent, close_rc,
                     install_complete ? "" : emsg);
        if (!install_complete) {
            snprintf(last_fail_msg, sizeof(last_fail_msg), "%s", emsg);
        }
        if (!install_complete && first_item) {
            int more = 0;
            if (rc == MTP_CANCELLED || rc == MTP_NO_SPACE || rc == MTP_DISCONNECTED || client->poisoned) {
                fatal_err = 1;
            }
            if (!psmtp_sync_lock(&g_job.lock)) {
                more = (!fatal_err && g_job.q_count > 0);
                psmtp_sync_unlock(&g_job.lock);
            }
            if (!more) {
                bg_signal_start(0, -1, rc, native_err, emsg);
                if (!psmtp_sync_lock(&g_job.lock)) {
                    g_job.q_count = 0;
                    g_job.fatal_stop = fatal_err;
                    if (rc == MTP_CANCELLED) {
                        g_job.state = PSMTP_DAEMON_STATE_CANCELLED;
                        bg_set_error_locked(rc, native_err, "Cancelled");
                    } else {
                        g_job.state = PSMTP_DAEMON_STATE_ERROR;
                        bg_set_error_locked(rc, native_err, emsg);
                    }
                    psmtp_sync_unlock(&g_job.lock);
                }
                if (rc == MTP_CANCELLED) (void)psmtp_notify("USB background install stopped.", out);
                else {
                    char nmsg[192];
                    snprintf(nmsg, sizeof(nmsg), "USB background install failed (%s %d 0x%08x %d%%).",
                             last_step, rc, native_err, last_percent);
                    (void)psmtp_notify(nmsg, out);
                }
                return rc;
            }
            /* First item failed softly while more queued items remain: unblock caller. */
            bg_signal_start(1, -1, 0, 0, "");
            first_item = 0;
        }
        if (psmtp_daemon_stopping() || rc == MTP_CANCELLED) {
            if (!psmtp_sync_lock(&g_job.lock)) {
                g_job.q_count = 0;
                g_job.fatal_stop = 1;
                g_job.state = PSMTP_DAEMON_STATE_CANCELLED;
                bg_set_error_locked(MTP_CANCELLED, native_err, "Cancelled");
                psmtp_sync_unlock(&g_job.lock);
            }
            (void)psmtp_notify("USB background install stopped.", out);
            return MTP_CANCELLED;
        }
        if (!install_complete) {
            int stop_all = (rc == MTP_NO_SPACE || rc == MTP_DISCONNECTED);
            if (!stop_all && !psmtp_sync_lock(&g_job.lock)) {
                ++g_job.q_failed;
                cur_pos = g_job.q_pos ? g_job.q_pos : 1u;
                cur_total = g_job.q_total ? g_job.q_total : 1u;
                psmtp_sync_unlock(&g_job.lock);
            }
            if (stop_all) {
                if (!psmtp_sync_lock(&g_job.lock)) {
                    ++g_job.q_failed;
                    cur_pos = g_job.q_pos ? g_job.q_pos : 1u;
                    cur_total = g_job.q_total ? g_job.q_total : 1u;
                    g_job.q_count = 0;
                    g_job.fatal_stop = 1;
                    g_job.state = PSMTP_DAEMON_STATE_ERROR;
                    bg_set_error_locked(rc, native_err, emsg);
                    psmtp_sync_unlock(&g_job.lock);
                }
                char nmsg[192];
                if (cur_total > 1u)
                    snprintf(nmsg, sizeof(nmsg), "USB BG queue %u/%u failed (%s %d 0x%08x %d%%).",
                             cur_pos, cur_total, last_step, rc, native_err, last_percent);
                else
                    snprintf(nmsg, sizeof(nmsg), "USB background install failed (%s %d 0x%08x %d%%).",
                             last_step, rc, native_err, last_percent);
                (void)psmtp_notify(nmsg, out);
                return rc;
            }
        }
        int hooks_dirty = (client->control_user || client->io_checkpoint || client->paused_ms || client->io_owner);
        /* Check if more items are queued before exiting the USB session. */
        int has_next = 0, hooks_blocked_more = 0;
        unsigned failed_cnt = 0;
        if (!psmtp_sync_lock(&g_job.lock)) {
            cur_pos = g_job.q_pos ? g_job.q_pos : 1u;
            cur_total = g_job.q_total ? g_job.q_total : 1u;
            failed_cnt = g_job.q_failed;
            if (g_job.q_count > 0 && !psmtp_daemon_stopping() && !hooks_dirty) {
                has_next = bg_pop_next_locked();
            } else {
                if (hooks_dirty && g_job.q_count > 0) {
                    hooks_blocked_more = 1;
                    g_job.q_count = 0;
                    snprintf(last_fail_msg, sizeof(last_fail_msg), "bridge busy close=%d", close_rc);
                    g_job.state = PSMTP_DAEMON_STATE_ERROR;
                    bg_set_error_locked(MTP_STATE, 0, last_fail_msg);
                } else if (install_complete && failed_cnt == 0) {
                    g_job.state = PSMTP_DAEMON_STATE_COMPLETE;
                    g_job.percent = 100;
                    g_job.progress_known = 1;
                    g_job.error[0] = 0;
                } else if (cur_total > 1u && failed_cnt < cur_total) {
                    g_job.state = PSMTP_DAEMON_STATE_COMPLETE;
                    g_job.percent = 100;
                    g_job.progress_known = 1;
                    snprintf(emsg, sizeof(emsg), "%u/%u ok (%s)", cur_total - failed_cnt, cur_total,
                             last_fail_msg[0] ? last_fail_msg : "err");
                    bg_set_error_locked(0, native_err, emsg);
                } else {
                    g_job.state = PSMTP_DAEMON_STATE_ERROR;
                    bg_set_error_locked(rc, native_err, emsg);
                }
            }
            psmtp_sync_unlock(&g_job.lock);
        }
        if (hooks_blocked_more) {
            bg_queue_log(cur_pos, cur_total, "hooks-dirty", MTP_STATE, 0, last_percent, close_rc,
                         "stopped before next item");
            (void)psmtp_notify("USB BG queue paused: previous bridge stayed busy.", out);
            return MTP_STATE;
        }
        if (has_next) {
            if (!install_complete) {
                char nmsg[192];
                snprintf(nmsg, sizeof(nmsg), "USB BG %u/%u failed (%s %d 0x%08x). Next...", cur_pos, cur_total, last_step, rc, native_err);
                (void)psmtp_notify(nmsg, out);
            }
            /* Let BGFT and Android MTP settle between queued packages. */
            sceKernelUsleep(1000000u);
            if (client->poisoned) {
                __atomic_store_n(&g_job.need_reconnect, 1, __ATOMIC_RELEASE);
                return MTP_DISCONNECTED;
            }
            continue;
        }
        if (cur_total > 1u) {
            char fmsg[192];
            if (failed_cnt == 0)
                snprintf(fmsg, sizeof(fmsg), "USB BG queue complete (%u/%u installed).", cur_total, cur_total);
            else if (failed_cnt < cur_total)
                snprintf(fmsg, sizeof(fmsg), "USB BG queue %u/%u ok; err: %.96s", cur_total - failed_cnt, cur_total,
                         last_fail_msg[0] ? last_fail_msg : "unknown");
            else
                snprintf(fmsg, sizeof(fmsg), "USB BG queue failed (%u/%u): %.96s", failed_cnt, cur_total,
                         last_fail_msg[0] ? last_fail_msg : "unknown");
            (void)psmtp_notify(fmsg, out);
        } else if (install_complete) {
            (void)psmtp_notify("USB background install complete.", out);
        } else {
            char nmsg[192];
            snprintf(nmsg, sizeof(nmsg), "USB background install failed (%s %d 0x%08x %d%%).",
                     last_step, rc, native_err, last_percent);
            (void)psmtp_notify(nmsg, out);
        }
        return install_complete ? 0 : rc;
    }
}

static void *install_worker(void *unused) {
    FILE *log = stdout;
    int attempt, rc = MTP_DISCONNECTED, reconnects = 0;
    (void)unused;
    for (attempt = 0; attempt < 4; ++attempt) {
        psmtp_ps4_options opts;
        memset(&opts, 0, sizeof(opts));
        opts.communicate = 1;
        opts.names = 0;
        opts.devices = bg_devices;
        opts.choose_device = bg_choose_device;
        opts.browse = bg_browse;
        __atomic_store_n(&g_job.browse_entered, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_job.need_reconnect, 0, __ATOMIC_RELEASE);
        rc = psmtp_ps4_diagnose(&opts, log);
        if (psmtp_daemon_stopping()) break;
        if (__atomic_load_n(&g_job.need_reconnect, __ATOMIC_ACQUIRE) && reconnects < 2) {
            ++reconnects;
            attempt = -1;
            sceKernelUsleep(750000u);
            continue;
        }
        if (__atomic_load_n(&g_job.browse_entered, __ATOMIC_ACQUIRE)) break;
        sceKernelUsleep(500000u);
    }
    (void)psmtp_install_shutdown(log);
    (void)psmtp_ps4_usb_suspend(log);
    if (!__atomic_load_n(&g_job.browse_entered, __ATOMIC_ACQUIRE)) {
        int was_started = 0;
        if (!psmtp_sync_lock(&g_job.lock)) {
            was_started = g_job.start_done;
            g_job.q_count = 0;
            if (was_started) {
                g_job.state = psmtp_daemon_stopping() ? PSMTP_DAEMON_STATE_CANCELLED : PSMTP_DAEMON_STATE_ERROR;
                bg_set_error_locked(psmtp_daemon_stopping() ? MTP_CANCELLED : MTP_DISCONNECTED, 0,
                                    "Could not reopen phone over USB");
            }
            psmtp_sync_unlock(&g_job.lock);
        }
        if (!was_started) {
            bg_signal_start(0, -1, psmtp_daemon_stopping() ? MTP_CANCELLED : (rc ? MTP_DISCONNECTED : MTP_IO),
                            0, "Could not open phone over USB");
        } else if (!psmtp_daemon_stopping()) {
            (void)psmtp_notify("USB background queue stopped (USB reconnect failed).", log);
        }
    }
    return NULL;
}

static int bg_net_load(bg_net_api *api) {
    int module;
    if (sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET)) return -1;
    module = psmtp_optional_module("libSceNet");
#define BG_NET(field, sym) do { if (psmtp_optional_symbol(module, #sym, &api->field, sizeof(api->field))) return -1; } while (0)
    BG_NET(init, sceNetInit);
    BG_NET(term, sceNetTerm);
    BG_NET(pool_create, sceNetPoolCreate);
    BG_NET(pool_destroy, sceNetPoolDestroy);
    BG_NET(socket, sceNetSocket);
    BG_NET(close, sceNetSocketClose);
    BG_NET(bind, sceNetBind);
    BG_NET(listen, sceNetListen);
    BG_NET(accept, sceNetAccept);
    BG_NET(option, sceNetSetsockopt);
    BG_NET(recv, sceNetRecv);
    BG_NET(send, sceNetSend);
#undef BG_NET
    return 0;
}

static void loopback_addr(uint8_t addr[16], unsigned port) {
    memset(addr, 0, 16);
    addr[0] = 16;
    addr[1] = 2;
    addr[2] = (uint8_t)(port >> 8);
    addr[3] = (uint8_t)port;
    addr[4] = 127;
    addr[7] = 1;
}

static void send_http(bg_net_api *net, int fd, int status, const char *reason, const char *body) {
    char buf[BG_IPC_MAX_RESP];
    size_t blen = strlen(body), at = 0;
    int n = snprintf(buf, sizeof(buf),
                     "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     status, reason, blen, body);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return;
    uint64_t start = bg_now_ms();
    while (at < (size_t)n) {
        int32_t sent = net->send(fd, buf + at, (size_t)n - at, BG_MSG_NOSIGNAL);
        if (sent > 0) { at += (size_t)sent; continue; }
        if (sent == 0 || bg_now_ms() - start >= 2000u) break;
        sceKernelUsleep(1000u);
    }
}

static int recv_http(bg_net_api *net, int fd, char *buf, size_t cap, size_t *out_len) {
    size_t got = 0, need_total = 0;
    uint64_t start = bg_now_ms();
    while (got + 1 < cap) {
        int32_t n = net->recv(fd, buf + got, cap - 1 - got, 0);
        if (n > 0) {
            char *hdr_end;
            got += (size_t)n;
            buf[got] = 0;
            hdr_end = strstr(buf, "\r\n\r\n");
            if (hdr_end) {
                if (!need_total) {
                    size_t hdr_len = (size_t)(hdr_end - buf) + 4u;
                    const char *cl = strstr(buf, "Content-Length:");
                    if (!cl) cl = strstr(buf, "content-length:");
                    size_t body_len = 0;
                    if (cl) {
                        cl += 15;
                        while (*cl == ' ' || *cl == '\t') ++cl;
                        while (*cl >= '0' && *cl <= '9') {
                            body_len = body_len * 10u + (size_t)(*cl - '0');
                            ++cl;
                        }
                    }
                    need_total = hdr_len + body_len;
                    if (need_total >= cap) return -1;
                }
                if (got >= need_total) { *out_len = got; return 0; }
            }
            continue;
        }
        if (n == 0) {
            if (got && strstr(buf, "\r\n\r\n")) { *out_len = got; return 0; }
            return -1;
        }
        if (bg_now_ms() - start >= 2000u) return -1;
        sceKernelUsleep(1000u);
    }
    return -1;
}

static int parse_u64(const char *s, uint64_t *out) {
    uint64_t v = 0;
    if (!s || !*s) return -1;
    while (*s) {
        if (*s < '0' || *s > '9') return -1;
        if (v > (UINT64_MAX - (uint64_t)(*s - '0')) / 10u) return -1;
        v = v * 10u + (uint64_t)(*s - '0');
        ++s;
    }
    *out = v;
    return 0;
}

static int parse_install_req(const char *body, psmtp_daemon_install_req *req) {
    char tmp[PSMTP_DAEMON_PATH_MAX * 2u + 4u];
    uint64_t v = 0;
    memset(req, 0, sizeof(*req));
    if (psmtp_daemon_kv_value(body, "vid", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->vendor_id = (uint16_t)v;
    if (psmtp_daemon_kv_value(body, "pid", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->product_id = (uint16_t)v;
    if (psmtp_daemon_kv_value(body, "storage", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->storage = (uint32_t)v;
    if (psmtp_daemon_kv_value(body, "parent", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->parent = (uint32_t)v;
    if (!psmtp_daemon_kv_value(body, "handle", tmp, sizeof(tmp)) || parse_u64(tmp, &v)) return -1;
    req->handle = (uint32_t)v;
    if (psmtp_daemon_kv_value(body, "size32", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->size32 = (uint32_t)v;
    if (!psmtp_daemon_kv_value(body, "exact_size", tmp, sizeof(tmp)) || parse_u64(tmp, &req->exact_size)) return -1;
    if (psmtp_daemon_kv_value(body, "extended", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->extended = v != 0;
    if (psmtp_daemon_kv_value(body, "boost", tmp, sizeof(tmp)) && !parse_u64(tmp, &v)) req->boost = v != 0;
    if (!psmtp_daemon_kv_value(body, "name", tmp, sizeof(tmp)) ||
        psmtp_daemon_hex_decode(tmp, req->name, sizeof(req->name)) || !req->name[0]) return -1;
    if (psmtp_daemon_kv_value(body, "modified", tmp, sizeof(tmp)))
        (void)psmtp_daemon_hex_decode(tmp, req->modified, sizeof(req->modified));
    if (psmtp_daemon_kv_value(body, "path", tmp, sizeof(tmp)))
        (void)psmtp_daemon_hex_decode(tmp, req->path, sizeof(req->path));
    return 0;
}

static void handle_status(bg_net_api *net, int fd) {
    char body[1280], name_hex[PSMTP_DAEMON_NAME_MAX * 2u + 2u], err_hex[PSMTP_DAEMON_ERR_MAX * 2u + 2u];
    int state = 0, task = -1, percent = 0, known = 0, preparing = 0, app_err = 0;
    unsigned q_pos = 0, q_total = 0, q_failed = 0;
    uint32_t native_err = 0;
    uint64_t done = 0, total = 0;
    name_hex[0] = 0;
    err_hex[0] = 0;
    if (!psmtp_sync_lock(&g_job.lock)) {
        state = g_job.state;
        task = g_job.task;
        percent = g_job.percent;
        known = g_job.progress_known;
        preparing = g_job.preparing;
        app_err = g_job.app_error;
        native_err = g_job.native_error;
        done = g_job.done;
        total = g_job.total;
        q_pos = g_job.q_pos;
        q_total = g_job.q_total;
        q_failed = g_job.q_failed;
        (void)psmtp_daemon_hex_encode(g_job.name, name_hex, sizeof(name_hex));
        (void)psmtp_daemon_hex_encode(g_job.error, err_hex, sizeof(err_hex));
        psmtp_sync_unlock(&g_job.lock);
    }
    snprintf(body, sizeof(body),
             "role=" PSMTP_DAEMON_ROLE "\n"
             "build=" PSMTP_DAEMON_BUILD_ID "\n"
             "state=%d\n"
             "task=%d\n"
             "percent=%d\n"
             "known=%d\n"
             "preparing=%d\n"
             "done=%" PRIu64 "\n"
             "total=%" PRIu64 "\n"
             "app_error=%d\n"
             "native_error=%08" PRIx32 "\n"
             "queue_pos=%u\n"
             "queue_total=%u\n"
             "queue_failed=%u\n"
             "name=%s\n"
             "error=%s\n",
             state, task, percent, known, preparing, done, total, app_err, native_err,
             q_pos, q_total, q_failed, name_hex, err_hex);
    send_http(net, fd, 200, "OK", body);
}

static void handle_install(bg_net_api *net, int fd, const char *body) {
    psmtp_daemon_install_req req;
    OrbisPthread prev = 0;
    int prev_started = 0;
    if (parse_install_req(body, &req)) {
        send_http(net, fd, 400, "Bad Request", "ok=0\nbusy=0\napp_error=-4\nnative_error=00000000\n");
        return;
    }
    if (psmtp_sync_lock(&g_job.lock)) {
        send_http(net, fd, 500, "Error", "ok=0\nbusy=0\napp_error=-1\nnative_error=00000000\n");
        return;
    }
    if (g_job.state == PSMTP_DAEMON_STATE_STARTING || g_job.state == PSMTP_DAEMON_STATE_INSTALLING) {
        if (g_job.q_count >= PSMTP_DAEMON_QUEUE_MAX) {
            psmtp_sync_unlock(&g_job.lock);
            send_http(net, fd, 409, "Conflict", "ok=0\nbusy=1\napp_error=-5\nnative_error=00000000\n");
            return;
        }
        if (req.vendor_id && g_job.req.vendor_id &&
            (req.vendor_id != g_job.req.vendor_id || req.product_id != g_job.req.product_id)) {
            psmtp_sync_unlock(&g_job.lock);
            send_http(net, fd, 409, "Conflict", "ok=0\nbusy=1\napp_error=-8\nnative_error=00000000\n");
            return;
        }
        unsigned slot = (g_job.q_head + g_job.q_count) % PSMTP_DAEMON_QUEUE_MAX;
        g_job.queue[slot] = req;
        ++g_job.q_count;
        ++g_job.q_total;
        unsigned q_total = g_job.q_total;
        psmtp_sync_unlock(&g_job.lock);
        char resp[160];
        snprintf(resp, sizeof(resp), "ok=1\ntask=-1\nqueued=1\nqueue_pos=%u\nqueue_total=%u\n", q_total, q_total);
        send_http(net, fd, 200, "OK", resp);
        return;
    }
    prev = g_job.worker;
    prev_started = g_job.worker_started;
    g_job.worker_started = 0;
    g_job.state = PSMTP_DAEMON_STATE_STARTING;
    g_job.task = -1;
    g_job.percent = 0;
    g_job.progress_known = 0;
    g_job.preparing = 0;
    g_job.done = 0;
    g_job.total = req.exact_size;
    g_job.app_error = 0;
    g_job.native_error = 0;
    g_job.start_done = 0;
    g_job.start_ok = 0;
    g_job.fatal_stop = 0;
    g_job.q_head = 0;
    g_job.q_count = 0;
    g_job.q_pos = 1;
    g_job.q_total = 1;
    g_job.q_failed = 0;
    g_job.error[0] = 0;
    g_job.req = req;
    snprintf(g_job.name, sizeof(g_job.name), "%s", req.name);
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_boost, req.boost != 0, __ATOMIC_RELEASE);
    psmtp_sync_unlock(&g_job.lock);
    if (prev_started) (void)scePthreadJoin(prev, NULL);
    if (scePthreadCreate(&g_job.worker, NULL, install_worker, NULL, "psmtp-bg-inst")) {
        if (!psmtp_sync_lock(&g_job.lock)) {
            g_job.state = PSMTP_DAEMON_STATE_ERROR;
            bg_set_error_locked(MTP_IO, 0, "Worker thread failed");
            psmtp_sync_unlock(&g_job.lock);
        }
        send_http(net, fd, 500, "Error", "ok=0\nbusy=0\napp_error=-1\nnative_error=00000000\n");
        return;
    }
    g_job.worker_started = 1;
    /* Wait for USB open + object resolve + BGFT start before returning ok=1. */
    uint64_t deadline = bg_now_ms() + 28000u;
    int started = 0, ok = 0, task = -1, app_err = MTP_TIMEOUT;
    uint32_t native_err = 0;
    char err_msg[PSMTP_DAEMON_ERR_MAX] = "Timed out starting USB background install";
    if (!psmtp_sync_lock(&g_job.lock)) {
        while (!g_job.start_done && bg_now_ms() < deadline && !__atomic_load_n(&g_quit, __ATOMIC_ACQUIRE)) {
            (void)psmtp_sync_wait(&g_job.lock, 50000u);
        }
        started = g_job.start_done;
        ok = g_job.start_ok;
        task = g_job.task;
        if (started && !ok) {
            app_err = g_job.app_error;
            native_err = g_job.native_error;
            snprintf(err_msg, sizeof(err_msg), "%s", g_job.error);
        }
        psmtp_sync_unlock(&g_job.lock);
    }
    if (started && ok) {
        char resp[160];
        snprintf(resp, sizeof(resp), "ok=1\ntask=%d\nqueued=0\nqueue_pos=1\nqueue_total=1\n", task);
        send_http(net, fd, 200, "OK", resp);
    } else {
        char err_hex[PSMTP_DAEMON_ERR_MAX * 2u + 2u], resp[640];
        (void)psmtp_daemon_hex_encode(err_msg, err_hex, sizeof(err_hex));
        snprintf(resp, sizeof(resp), "ok=0\nbusy=0\napp_error=%d\nnative_error=%08" PRIx32 "\nerror=%s\n",
                 app_err, native_err, err_hex);
        send_http(net, fd, 500, "Error", resp);
    }
}

int main(void) {
    bg_net_api net;
    uint8_t addr[16];
    int pool = -1, listener = -1, on = 1, attempt;
    memset(&net, 0, sizeof(net));
    memset(&g_job, 0, sizeof(g_job));
    g_job.task = -1;
    (void)sceSysmoduleLoadModuleInternal(BG_SYSMOD_USER_SERVICE);
    (void)sceUserServiceInitialize(NULL);
    (void)sceSysmoduleLoadModuleInternal(BG_SYSMOD_SYSTEM_SERVICE);
    (void)sceSystemServiceRegisterDaemon();
    if (psmtp_sync_init(&g_job.lock)) return 1;
    if (bg_net_load(&net) || psmtp_lan_net_acquire(net.init)) return 1;
    pool = net.pool_create("psmtp-bg", 262144, 0);
    if (pool < 0) { psmtp_lan_net_release(net.term); return 1; }
    listener = net.socket("psmtp-bg", 2, 1, 0);
    if (listener < 0) { net.pool_destroy(pool); psmtp_lan_net_release(net.term); return 1; }
    (void)net.option(listener, BG_SOL_SOCKET, BG_SO_REUSEADDR, &on, sizeof(on));
    (void)net.option(listener, BG_SOL_SOCKET, BG_SO_NBIO, &on, sizeof(on));
    loopback_addr(addr, PSMTP_DAEMON_PORT);
    for (attempt = 0; attempt < 20; ++attempt) {
        if (!net.bind(listener, (const OrbisNetSockaddr *)addr, sizeof(addr))) break;
        sceKernelUsleep(250000u);
    }
    if (attempt == 20 || net.listen(listener, 4)) {
        (void)net.close(listener);
        net.pool_destroy(pool);
        psmtp_lan_net_release(net.term);
        return 1;
    }
    while (!__atomic_load_n(&g_quit, __ATOMIC_ACQUIRE)) {
        int fd = net.accept(listener, NULL, NULL);
        if (fd < 0) { sceKernelUsleep(50000u); continue; }
        (void)net.option(fd, BG_SOL_SOCKET, BG_SO_NBIO, &on, sizeof(on));
        char req_buf[BG_IPC_MAX_REQ];
        size_t req_len = 0;
        if (!recv_http(&net, fd, req_buf, sizeof(req_buf), &req_len)) {
            char *hdr_end = strstr(req_buf, "\r\n\r\n");
            const char *body = hdr_end ? hdr_end + 4 : "";
            if (!strncmp(req_buf, "GET /status ", 12)) {
                handle_status(&net, fd);
            } else if (!strncmp(req_buf, "POST /install ", 14)) {
                handle_install(&net, fd, body);
            } else if (!strncmp(req_buf, "POST /stop ", 11)) {
                __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
                send_http(&net, fd, 200, "OK", "ok=1\n");
            } else if (!strncmp(req_buf, "POST /quit ", 11)) {
                int busy = 0;
                if (!psmtp_sync_lock(&g_job.lock)) {
                    busy = (g_job.state == PSMTP_DAEMON_STATE_STARTING ||
                            g_job.state == PSMTP_DAEMON_STATE_INSTALLING ||
                            g_job.q_count > 0);
                    psmtp_sync_unlock(&g_job.lock);
                }
                if (busy) {
                    send_http(&net, fd, 409, "Conflict", "ok=0\nbusy=1\n");
                } else {
                    send_http(&net, fd, 200, "OK", "ok=1\n");
                    __atomic_store_n(&g_quit, 1, __ATOMIC_RELEASE);
                }
            } else {
                send_http(&net, fd, 404, "Not Found", "ok=0\n");
            }
        }
        (void)net.close(fd);
    }
    if (g_job.worker_started) (void)scePthreadJoin(g_job.worker, NULL);
    (void)net.close(listener);
    net.pool_destroy(pool);
    psmtp_lan_net_release(net.term);
    psmtp_sync_destroy(&g_job.lock);
    (void)sceSystemServiceLoadExec("exit", NULL);
    return 0;
}
