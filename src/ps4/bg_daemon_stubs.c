/*
 * PS MTP Explorer Next
 * Copyright (C) 2026 nueex / Manunu-ai
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "bg_daemon_proto.h"
#include "download.h"
#include "lan_server.h"
#include "lifecycle.h"
#include "optional_module.h"
#include "work_io.h"
#include <orbis/libkernel.h>
#include <stdint.h>
#include <time.h>

static unsigned daemon_net_users;
static int daemon_net_lock;
static int32_t (*daemon_timedjoin)(void *, void **, const struct timespec *);
static int daemon_timedjoin_checked;

static void daemon_lock_net(void) {
    while (__atomic_exchange_n(&daemon_net_lock, 1, __ATOMIC_ACQUIRE)) sceKernelUsleep(1000);
}

int psmtp_lan_net_acquire(int (*init)(void)) {
    int rc;
    daemon_lock_net();
    rc = daemon_net_users ? 0 : init();
    if (!rc) ++daemon_net_users;
    __atomic_store_n(&daemon_net_lock, 0, __ATOMIC_RELEASE);
    return rc;
}

void psmtp_lan_net_release(void (*term)(void)) {
    daemon_lock_net();
    if (daemon_net_users && !--daemon_net_users && term) term();
    __atomic_store_n(&daemon_net_lock, 0, __ATOMIC_RELEASE);
}

int psmtp_lifecycle_requested(void) {
    return psmtp_daemon_stopping();
}

void psmtp_lifecycle_mark(const char *stage, int status) {
    (void)stage;
    (void)status;
}

int psmtp_lifecycle_join(void *thread, void **result, unsigned timeout_ms) {
    struct timespec deadline;
    if (!__atomic_load_n(&daemon_timedjoin_checked, __ATOMIC_ACQUIRE)) {
        int module = psmtp_optional_module("libkernel");
        (void)psmtp_optional_symbol(module, "scePthreadTimedjoin", &daemon_timedjoin, sizeof(daemon_timedjoin));
        __atomic_store_n(&daemon_timedjoin_checked, 1, __ATOMIC_RELEASE);
    }
    if (!daemon_timedjoin || clock_gettime(CLOCK_REALTIME, &deadline)) return -1;
    deadline.tv_sec += (time_t)(timeout_ms / 1000u);
    deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    return daemon_timedjoin(thread, result, &deadline);
}

int psmtp_stream_boost_get(void) {
    return psmtp_daemon_boost_get();
}

int psmtp_stream_download(mtp_client *client, uint32_t handle, uint64_t size, uint8_t *buffer, size_t capacity,
                          mtp_download_consume consume, mtp_download_progress progress, void *user,
                          mtp_download_stats *stats, FILE *log) {
    (void)client; (void)handle; (void)size; (void)buffer; (void)capacity;
    (void)consume; (void)progress; (void)user; (void)stats; (void)log;
    return MTP_UNSUPPORTED;
}

void psmtp_work_bind_io(psmtp_work_io_scope *scope, int (*flush)(void *), int (*validate)(void *), void *user) {
    if (scope) scope->work = NULL;
    (void)flush;
    (void)validate;
    (void)user;
}

void psmtp_work_unbind_io(psmtp_work_io_scope *scope) {
    if (scope) scope->work = NULL;
}
