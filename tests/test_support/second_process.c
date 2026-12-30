// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "second_process.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/platform/platform.h"
#include "test_support.h"

#if DSD_PLATFORM_WIN_NATIVE
#include <wchar.h>
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define POLL_MS 2U

int
dsd_test_mark_set(const char* dir, const char* name) {
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(path, sizeof path, dir, name) != 0) {
        return -1;
    }
    char temp[DSD_TEST_PATH_MAX + 16];
    FILE* fp = dsd_fopen_private_temp_for_replace(path, temp, sizeof temp, "wb");
    if (!fp) {
        return -1;
    }
    if (fclose(fp) != 0 || dsd_rename_noreplace(temp, path, NULL) != 0) {
        const int was_set = errno == EEXIST;
        (void)dsd_remove_file(temp);
        return was_set ? 0 : -1;
    }
    return 0;
}

int
dsd_test_mark_is_set(const char* dir, const char* name) {
    char path[DSD_TEST_PATH_MAX];
    return dsd_test_path_join(path, sizeof path, dir, name) == 0 && dsd_path_exists_nofollow(path) == 1;
}

int
dsd_test_mark_await(const char* dir, const char* name) {
    const uint64_t start_ms = dsd_realtime_mono_ms();
    while (!dsd_test_mark_is_set(dir, name)) {
        if (dsd_realtime_mono_ms() - start_ms > DSD_TEST_TURN_LIMIT_MS) {
            DSD_FPRINTF(stderr, "the mark %s was not set in time\n", name);
            return -1;
        }
        dsd_sleep_ms(POLL_MS);
    }
    return 0;
}

void
dsd_test_mark_clear(const char* dir, const char* name) {
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(path, sizeof path, dir, name) == 0) {
        (void)dsd_remove_file(path);
    }
}

#if DSD_PLATFORM_WIN_NATIVE

struct dsd_test_process {
    HANDLE handle;
};

/* A command line being put together. */
typedef struct {
    wchar_t text[4096];
    size_t len;
} command_line;

static void
command_put(command_line* cmd, wchar_t c, size_t times) {
    for (size_t i = 0; i < times && cmd->len + 1U < sizeof cmd->text / sizeof cmd->text[0]; i++) {
        cmd->text[cmd->len++] = c;
    }
}

/* One argument, quoted as the C runtime of the new process takes it apart: backslashes count double before a quote. */
static void
command_add(command_line* cmd, const wchar_t* arg) {
    size_t slashes = 0;
    command_put(cmd, L' ', cmd->len > 0U ? 1U : 0U);
    command_put(cmd, L'"', 1U);
    for (; *arg != L'\0'; arg++) {
        if (*arg == L'\\') {
            slashes++;
            continue;
        }
        command_put(cmd, L'\\', *arg == L'"' ? (2U * slashes) + 1U : slashes);
        command_put(cmd, *arg, 1U);
        slashes = 0;
    }
    command_put(cmd, L'\\', 2U * slashes);
    command_put(cmd, L'"', 1U);
}

/* The arguments come from main()'s argv, so they are in the ANSI code page. */
static int
command_add_ansi(command_line* cmd, const char* arg) {
    wchar_t wide[DSD_TEST_PATH_MAX];
    if (MultiByteToWideChar(CP_ACP, 0, arg, -1, wide, DSD_TEST_PATH_MAX) <= 0) {
        return -1;
    }
    command_add(cmd, wide);
    return 0;
}

dsd_test_process*
dsd_test_process_start(dsd_test_process_main entry, const char* const* args) {
    (void)entry; /* main() of the new process comes to it */
    static command_line cmd;
    DSD_MEMSET(&cmd, 0, sizeof cmd);
    wchar_t exe[DSD_TEST_PATH_MAX];
    const DWORD exe_len = GetModuleFileNameW(NULL, exe, DSD_TEST_PATH_MAX);
    if (exe_len == 0 || exe_len >= DSD_TEST_PATH_MAX) {
        return NULL;
    }
    command_add(&cmd, exe);
    for (size_t i = 0; args[i] != NULL; i++) {
        if (command_add_ansi(&cmd, args[i]) != 0) {
            return NULL;
        }
    }
    dsd_test_process* process = (dsd_test_process*)calloc(1, sizeof *process);
    if (!process) {
        return NULL;
    }
    /* Handles that may be inherited are, the standard streams among them: a lock's must not be one. */
    STARTUPINFOW startup;
    PROCESS_INFORMATION info;
    DSD_MEMSET(&startup, 0, sizeof startup);
    DSD_MEMSET(&info, 0, sizeof info);
    startup.cb = sizeof startup;
    if (!CreateProcessW(exe, cmd.text, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &info)) {
        free(process);
        return NULL;
    }
    CloseHandle(info.hThread);
    process->handle = info.hProcess;
    return process;
}

/* Wait for the end and forget the process: its exit code in @p out_code, or -1. */
static int
process_finish(dsd_test_process* process, DWORD* out_code) {
    const int ended = WaitForSingleObject(process->handle, DSD_TEST_TURN_LIMIT_MS) == WAIT_OBJECT_0;
    if (!ended) {
        (void)TerminateProcess(process->handle, 1);
        (void)WaitForSingleObject(process->handle, INFINITE);
    }
    const int rc = ended && GetExitCodeProcess(process->handle, out_code) ? 0 : -1;
    CloseHandle(process->handle);
    free(process);
    return rc;
}

int
dsd_test_process_wait(dsd_test_process* process) {
    DWORD code = 0;
    return process && process_finish(process, &code) == 0 ? (int)code : -1;
}

int
dsd_test_process_kill(dsd_test_process* process) {
    if (!process) {
        return -1;
    }
    if (!TerminateProcess(process->handle, 1)) {
        CloseHandle(process->handle);
        free(process);
        return -1;
    }
    DWORD code = 0;
    return process_finish(process, &code);
}

#else

struct dsd_test_process {
    pid_t pid;
};

/* The highest descriptor that is open. */
static int
highest_descriptor(void) {
    int highest = STDERR_FILENO;
    DIR* dir = opendir("/dev/fd");
    if (!dir) {
        const long limit = sysconf(_SC_OPEN_MAX);
        return limit > 0 && limit < INT_MAX ? (int)limit : INT_MAX;
    }
    const struct dirent* ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        char* end = NULL;
        const long fd = strtol(ent->d_name, &end, 10);
        if (end != ent->d_name && *end == '\0' && fd > highest && fd < INT_MAX) {
            highest = (int)fd;
        }
    }
    (void)closedir(dir);
    return highest;
}

/* The descriptors a program started here would not get. */
static void
close_on_exec_descriptors(void) {
    const int highest = highest_descriptor();
    for (int fd = 0; fd <= highest; fd++) {
        const int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && (flags & FD_CLOEXEC) != 0) {
            (void)close(fd);
        }
    }
}

dsd_test_process*
dsd_test_process_start(dsd_test_process_main entry, const char* const* args) {
    static char text[DSD_TEST_PROCESS_ARGS + 1][DSD_TEST_PATH_MAX];
    char* argv[DSD_TEST_PROCESS_ARGS + 2];
    int argc = 0;
    DSD_SNPRINTF(text[argc++], sizeof text[0], "second");
    for (size_t i = 0; args[i] != NULL; i++) {
        if (argc > DSD_TEST_PROCESS_ARGS) {
            return NULL;
        }
        DSD_SNPRINTF(text[argc++], sizeof text[0], "%s", args[i]);
    }
    for (int i = 0; i < argc; i++) {
        argv[i] = text[i];
    }
    argv[argc] = NULL;
    dsd_test_process* process = (dsd_test_process*)calloc(1, sizeof *process);
    if (!process) {
        return NULL;
    }
    (void)fflush(NULL); /* or both would write what is still waiting */
    process->pid = fork();
    if (process->pid == 0) {
        close_on_exec_descriptors();
        const int code = entry(argc, argv);
        (void)fflush(NULL);
        _exit(code);
    }
    if (process->pid < 0) {
        free(process);
        return NULL;
    }
    return process;
}

/* waitpid() that a signal does not end. */
static pid_t
wait_for(pid_t pid, int* status, int options) {
    pid_t got = -1;
    do {
        got = waitpid(pid, status, options);
    } while (got < 0 && errno == EINTR);
    return got;
}

int
dsd_test_process_wait(dsd_test_process* process) {
    if (!process) {
        return -1;
    }
    const pid_t pid = process->pid;
    free(process);
    int status = 0;
    const uint64_t start_ms = dsd_realtime_mono_ms();
    pid_t got = wait_for(pid, &status, WNOHANG);
    while (got == 0) {
        if (dsd_realtime_mono_ms() - start_ms > DSD_TEST_TURN_LIMIT_MS) {
            (void)kill(pid, SIGKILL);
            (void)wait_for(pid, &status, 0);
            return -1;
        }
        dsd_sleep_ms(POLL_MS);
        got = wait_for(pid, &status, WNOHANG);
    }
    return got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int
dsd_test_process_kill(dsd_test_process* process) {
    if (!process) {
        return -1;
    }
    const pid_t pid = process->pid;
    free(process);
    int status = 0;
    const int sent = kill(pid, SIGKILL);
    return sent == 0 && wait_for(pid, &status, 0) == pid && WIFSIGNALED(status) ? 0 : -1;
}

int
dsd_test_process_stop(const dsd_test_process* process) {
    int status = 0;
    return kill(process->pid, SIGSTOP) == 0 && wait_for(process->pid, &status, WUNTRACED) == process->pid
                   && WIFSTOPPED(status)
               ? 0
               : -1;
}

int
dsd_test_process_continue(const dsd_test_process* process) {
    return kill(process->pid, SIGCONT);
}

#endif
