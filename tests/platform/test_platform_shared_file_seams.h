// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The calls test_platform_shared_file_seams.c stands in for, by the names GNU ld's --wrap gives them. */

#ifndef DSD_NEO_TESTS_PLATFORM_TEST_PLATFORM_SHARED_FILE_SEAMS_H_
#define DSD_NEO_TESTS_PLATFORM_TEST_PLATFORM_SHARED_FILE_SEAMS_H_

#include <stdint.h>
#include <sys/types.h>

#include "link_seam.h"

struct statfs;

int real_flock(int fd, int op) DSD_TEST_LINK_NAME(__real_flock);
int seam_flock(int fd, int op) DSD_TEST_LINK_NAME(__wrap_flock);
int real_fchmod(int fd, mode_t mode) DSD_TEST_LINK_NAME(__real_fchmod);
int seam_fchmod(int fd, mode_t mode) DSD_TEST_LINK_NAME(__wrap_fchmod);
int real_fsync(int fd) DSD_TEST_LINK_NAME(__real_fsync);
int seam_fsync(int fd) DSD_TEST_LINK_NAME(__wrap_fsync);
uid_t real_geteuid(void) DSD_TEST_LINK_NAME(__real_geteuid);
uid_t seam_geteuid(void) DSD_TEST_LINK_NAME(__wrap_geteuid);
uint64_t real_monotonic_ns(void) DSD_TEST_LINK_NAME(__real_dsd_time_monotonic_ns);
uint64_t seam_monotonic_ns(void) DSD_TEST_LINK_NAME(__wrap_dsd_time_monotonic_ns);
void real_sleep_ns(uint64_t ns) DSD_TEST_LINK_NAME(__real_dsd_sleep_ns);
void seam_sleep_ns(uint64_t ns) DSD_TEST_LINK_NAME(__wrap_dsd_sleep_ns);
int real_fd_is_at_path(int fd, const char* path) DSD_TEST_LINK_NAME(__real_dsd_fd_is_at_path_internal);
int seam_fd_is_at_path(int fd, const char* path) DSD_TEST_LINK_NAME(__wrap_dsd_fd_is_at_path_internal);
/* 64-bit file offsets make glibc call the second of these; another C library calls the first. */
int seam_fstatfs(int fd, struct statfs* out) DSD_TEST_LINK_NAME(__wrap_fstatfs);
int seam_fstatfs64(int fd, struct statfs* out) DSD_TEST_LINK_NAME(__wrap_fstatfs64);

#endif /* DSD_NEO_TESTS_PLATFORM_TEST_PLATFORM_SHARED_FILE_SEAMS_H_ */
