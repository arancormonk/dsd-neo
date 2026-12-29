// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "launch_window.h"

#include <dsd-neo/platform/platform.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

#define WINDOW_PROGRAM L"dsd-neo-gui.exe"
#define PATH_CHARS     32768

/* Who has the start: a semaphore of one, which the window's program takes right before it says "open", and Ctrl+C or a
 * closed console takes to call it off. Whoever comes second finds it gone: a window that is open is never ended here, and
 * one called off never opens, also if this process is gone by then. */
static HANDLE g_start = NULL;
/* The program while its word is awaited. The console calls the handler on a thread of its own. */
static HANDLE volatile g_child = NULL;
static volatile LONG g_cancelled = 0;
/* The start is this program's own again: what the console sends does what it does without a window. */
static volatile LONG g_over = 0;

static int
is_set(volatile LONG* flag) {
    return InterlockedCompareExchange(flag, 0, 0) != 0;
}

static BOOL WINAPI
cancel(DWORD event) {
    (void)event;
    if (!is_set(&g_cancelled)) {
        if (WaitForSingleObject(g_start, 0) != WAIT_OBJECT_0) {
            return !is_set(&g_over); // the window has it, or this program took it back
        }
        InterlockedExchange(&g_cancelled, 1);
    }
    HANDLE child = InterlockedCompareExchangePointer((PVOID volatile*)&g_child, NULL, NULL);
    if (child != NULL) {
        (void)TerminateProcess(child, 1);
    }
    return TRUE;
}

/* The window's program beside this one; NULL without one. The caller frees it. */
static wchar_t*
find_program(void) {
    wchar_t* path = (wchar_t*)calloc(PATH_CHARS, sizeof *path);
    if (path == NULL) {
        return NULL;
    }
    const DWORD length = GetModuleFileNameW(NULL, path, PATH_CHARS);
    wchar_t* slash = length > 0 && length < PATH_CHARS ? wcsrchr(path, L'\\') : NULL;
    if (slash != NULL && (size_t)(slash + 1 - path) + wcslen(WINDOW_PROGRAM) < PATH_CHARS) {
        (void)wcscpy_s(slash + 1, PATH_CHARS - (size_t)(slash + 1 - path), WINDOW_PROGRAM);
        const DWORD attributes = GetFileAttributesW(path);
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return path;
        }
    }
    free(path);
    return NULL;
}

/* A service and a remote shell have a window station nobody sees. */
static int
has_screen(void) {
    USEROBJECTFLAGS flags = {0};
    DWORD needed = 0;
    const HWINSTA station = GetProcessWindowStation();
    return station != NULL && GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof flags, &needed)
           && (flags.dwFlags & WSF_VISIBLE) != 0;
}

/* Start @p program with @p out and the start's semaphore, and nothing else of this process, inherited. */
static int
spawn(const wchar_t* program, HANDLE out, PROCESS_INFORMATION* process) {
    int started = 0;
    SIZE_T size = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)calloc(1, size);
    const size_t line_chars = wcslen(program) + 64U;
    wchar_t* line = (wchar_t*)calloc(line_chars, sizeof *line);
    if (list != NULL && line != NULL && InitializeProcThreadAttributeList(list, 1, 0, &size)) {
        HANDLE inherited[2] = {out, g_start};
        STARTUPINFOEXW startup = {0};
        startup.StartupInfo.cb = sizeof startup;
        startup.lpAttributeList = list;
        // A handle fits 32 bits, whatever the size of the processes that share it.
        const int written = swprintf_s(line, line_chars, L"\"%ls\" --launched=%lu,%lu", program, HandleToULong(out),
                                       HandleToULong(g_start));
        // A Windows too old for the window lacks some of the DLLs it needs. The start then just fails, as it does for
        // any other reason: without this, inherited by the window, Windows first shows a message about the DLL.
        const UINT mode = SetErrorMode(SEM_FAILCRITICALERRORS);
        (void)SetErrorMode(mode | SEM_FAILCRITICALERRORS);
        started = written > 0
                  && UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof inherited,
                                               NULL, NULL)
                  && CreateProcessW(program, line, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                                    &startup.StartupInfo, process);
        (void)SetErrorMode(mode);
        DeleteProcThreadAttributeList(list);
    }
    free(line);
    free(list);
    return started;
}

static void
read_word(HANDLE in, char* word, size_t size) {
    size_t have = 0;
    DWORD got = 0;
    while (have + 1U < size && ReadFile(in, word + have, (DWORD)(size - 1U - have), &got, NULL) && got > 0) {
        have += got;
        if (memchr(word, '\n', have) != NULL) {
            break;
        }
    }
    word[have] = '\0';
    word[strcspn(word, "\r\n")] = '\0';
}

/* No window came of it. Take the start back, for the terminal: false when it had been called off. */
static int
take_back(void) {
    InterlockedExchange(&g_over, 1);
    return WaitForSingleObject(g_start, 0) == WAIT_OBJECT_0;
}

static dsd_window_result
follow(const PROCESS_INFORMATION* process, HANDLE in, int* exit_rc) {
    char word[16];
    // The user started this one, and the window stands for it, or hands the right on to one that is open. It has Qt to load
    // before it can do that, so this comes first.
    (void)AllowSetForegroundWindow(process->dwProcessId);
    InterlockedExchangePointer((PVOID volatile*)&g_child, process->hProcess);
    if (is_set(&g_cancelled)) {
        (void)TerminateProcess(process->hProcess, 1); // asked before the handler knew what to end
    }
    read_word(in, word, sizeof word);
    const int stands = strcmp(word, "open") == 0 || strcmp(word, "raised") == 0;
    if (!stands && strcmp(word, "busy") != 0) {
        (void)WaitForSingleObject(process->hProcess, INFINITE); // still to be ended by Ctrl+C if it hangs
    }
    InterlockedExchangePointer((PVOID volatile*)&g_child, NULL);
    if (stands || strcmp(word, "busy") == 0) {
        *exit_rc = stands ? 0 : 1;
        return DSD_WINDOW_DONE;
    }
    return DSD_WINDOW_FAILED;
}

dsd_window_result
dsd_launch_window(const char* argv0, int* exit_rc) {
    (void)argv0;
    wchar_t* program = find_program();
    if (program == NULL) {
        return DSD_WINDOW_NO_PROGRAM;
    }
    if (!has_screen()) {
        free(program);
        return DSD_WINDOW_NO_SCREEN;
    }
    dsd_window_result result = DSD_WINDOW_FAILED;
    SECURITY_ATTRIBUTES inherited = {sizeof inherited, NULL, TRUE};
    HANDLE in = NULL;
    HANDLE out = NULL;
    g_start = CreateSemaphoreW(&inherited, 1, 1, NULL);
    if (g_start != NULL && CreatePipe(&in, &out, &inherited, 0)) {
        (void)SetHandleInformation(in, HANDLE_FLAG_INHERIT, 0);
        InterlockedExchange(&g_cancelled, 0);
        InterlockedExchange(&g_over, 0);
        (void)SetConsoleCtrlHandler(cancel, TRUE);
        PROCESS_INFORMATION process = {0};
        const int started = spawn(program, out, &process);
        (void)CloseHandle(out);
        if (started) {
            result = follow(&process, in, exit_rc);
            (void)CloseHandle(process.hThread);
            (void)CloseHandle(process.hProcess);
        }
        if (result == DSD_WINDOW_FAILED && !take_back()) {
            *exit_rc = 1;
            result = DSD_WINDOW_DONE;
        }
        (void)SetConsoleCtrlHandler(cancel, FALSE);
        (void)CloseHandle(in);
    }
    free(program); // g_start stays: the handler can still be running on its thread
    return result;
}
