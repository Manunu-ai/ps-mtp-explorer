/*
 * PS MTP Explorer Next
 * Original Author: nueex
 * Copyright (C) 2026 nueex
 * SPDX-License-Identifier: GPL-3.0-or-later
 * GNU GPL version 3 or later; see LICENSE and LICENSING.md.
 * WITHOUT ANY WARRANTY; see LICENSE.
 */
#ifndef PSMTP_REMOTE_URLS_H
#define PSMTP_REMOTE_URLS_H
#include <stdio.h>
#include <stddef.h>
#define PSMTP_REMOTE_URL_MAX 1024u
#define PSMTP_REMOTE_URL_HISTORY 5u
#define PSMTP_REMOTE_URLS_PATH "/data/psmtp-next/recent_urls.cfg"
#define PSMTP_REMOTE_URLS_TEMP "/data/psmtp-next/recent_urls.tmp"

/* Returns 1 if url is a valid plain http:// or https:// PKG URL candidate. */
int psmtp_remote_url_valid(const char *url);
/* Extracts "http(s)://host[:port]/" prefix if present, else writes "http://". */
void psmtp_remote_url_prefix(const char *url, char *out, size_t cap);
/* Derives a clean display filename from the URL path (fallback: "remote.pkg"). */
void psmtp_remote_url_name(const char *url, char *out, size_t cap);
/* Loads up to PSMTP_REMOTE_URL_HISTORY recent URLs. Missing file returns 0 with *count=0. */
int psmtp_remote_urls_load(char urls[PSMTP_REMOTE_URL_HISTORY][PSMTP_REMOTE_URL_MAX], size_t *count, FILE *log);
/* Prepends url (deduplicated) and persists atomically. */
int psmtp_remote_urls_save(const char *url, FILE *log);
#endif
