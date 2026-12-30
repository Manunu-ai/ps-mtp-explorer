/*
 * PS MTP Explorer Next - Resident USB Background Daemon Client
 * Copyright (C) 2026 nueex / Manunu-ai
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PSMTP_BG_DAEMON_CLIENT_H
#define PSMTP_BG_DAEMON_CLIENT_H
#include "bg_daemon_proto.h"
#include <stdio.h>

int psmtp_daemon_status(psmtp_daemon_status_info *out, FILE *log);
/* Returns: 1 = ready & idle, 2 = running & busy, 0 = unavailable/failed. */
int psmtp_daemon_ensure(FILE *log, char *err_out, size_t err_cap);
int psmtp_daemon_start_install(const psmtp_daemon_install_req *req, psmtp_daemon_reply *reply, FILE *log);
int psmtp_daemon_stop(FILE *log);
#endif
