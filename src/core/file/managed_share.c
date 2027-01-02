// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Two programs of one user on the managed files (<dsd-neo/core/managed_share.h>).
 *
 * The lock between the programs orders every writer of a lease, this program's threads included, since each takes it on
 * its own handle. s_mu guards the lease in memory and is held for no file operation, so the thread that decodes meets
 * no wait at it. The file always names at least what the list in memory does.
 */

#include <ctype.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/private_dir.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#define MANAGED_THREAD_LOCAL __declspec(thread)
#else
#define MANAGED_THREAD_LOCAL _Thread_local
#endif

#ifdef _WIN32
#define MANAGED_SEPS "/\\"
#else
#define MANAGED_SEPS "/"
#endif

#define MANAGED_PATH_MAX   2048
#define MANAGED_SLOTS      64
#define MANAGED_DIRS_MAX   99                     /* folders of generated files one slot keeps */
#define MANAGED_WAIT_NS    (1000ULL * 1000000ULL) /* how long anybody but the decoding thread waits for the lock */
#define MANAGED_LEASE_MAX  (16L * 1024L * 1024L)  /* a longer lease is a broken one */
#define MANAGED_EVERY_FILE "*"
#define MANAGED_STAGING    "imports/.staging"
#define MANAGED_LETTERS    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"

/* Where a path leads. */
enum {
    ROOT_IMPORTS = 0,
    ROOT_LIBRARY,
    ROOT_SESSIONS,
    ROOT_LOCK,                 /* the lock file itself */
    ROOT_COUNT,                /* so many names below the config folder */
    ROOT_PROFILE = ROOT_COUNT, /* a decryption profile, no path */
    ROOT_ANYTHING,             /* whatever a lease names, for who asks whether it names something */
    ROOT_UNKNOWN,              /* cannot be told: treated as managed, and refused */
    ROOT_NONE,                 /* not managed */
};

static const char* const k_roots[ROOT_COUNT] = {"imports", "library", "library.sessions", "library.lock"};

/* One file on this program's lease, by its name below the config folder. */
typedef struct {
    char* name;
    uint64_t serial;   /* when it was added, counted */
    int published;     /* the lease as it was last written has it */
    int used;          /* a load has asked for it: it stays */
    unsigned reserved; /* commands on their way that name it, and writes of the lease that add it */
} managed_entry;

/* What was at a path when an export to it was chosen. */
typedef struct {
    dsd_file_mark_t mark; /* zero-filled: nothing */
    int known;            /* 0: it could not be told, and nothing may go there */
} managed_seen;

typedef struct {
    char* name;
    managed_seen seen;
} managed_choice;

/* Set by dsd_managed_share(), before there are threads. */
static dsd_managed_mode s_mode;
static char s_config_dir[MANAGED_PATH_MAX];
static char s_program[64];
static int s_lock_errno; /* why the lock does not work */
static int s_no_right;   /* DSD_MANAGED_NO_LOCKS: because this user may not write there */

static dsd_mutex_t s_mu; /* made by dsd_managed_share() */

/* Guarded by s_mu. */
static dsd_file_lock* s_slot; /* taken only with the lock between the programs held */
static int s_slot_number;
static char s_no_slot[128]; /* why there is none */
static unsigned s_session;  /* the session's number, 0 for none; its thread knows the same one */
static unsigned s_sessions_begun;
static uint64_t s_turn; /* counts the beginnings and ends of sessions: a reservation is good within one */
static int s_running;
static int s_every_file; /* the lease reads "*" */
static int s_stale;      /* the lease may name files the list does not any more */
static managed_entry* s_entries;
static size_t s_entry_count;
static size_t s_entry_capacity;
static uint64_t s_entry_serial;
static managed_choice* s_choices;
static size_t s_choice_count;

static MANAGED_THREAD_LOCAL unsigned t_session;
static MANAGED_THREAD_LOCAL char t_refusal[192];
static MANAGED_THREAD_LOCAL int t_refused_by_own; /* it is this program's own session that uses the file */

static void
managed_refusal_forget(void) {
    t_refusal[0] = '\0';
    t_refused_by_own = 0;
}

int
dsd_managed_is_shared(void) {
    return s_mode != DSD_MANAGED_UNSHARED;
}

dsd_managed_mode
dsd_managed_current_mode(void) {
    return s_mode;
}

const char*
dsd_managed_config_dir(void) {
    return s_config_dir;
}

const char*
dsd_managed_refusal(void) {
    return t_refusal;
}

void
dsd_managed_refuse_with(const char* why) {
    managed_refusal_forget();
    DSD_SNPRINTF(t_refusal, sizeof t_refusal, "%s", why);
}

int
dsd_managed_refused_by_own(void) {
    return t_refused_by_own;
}

static dsd_managed_status
managed_refuse(dsd_managed_status status) {
    if (status == DSD_MANAGED_BUSY) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "locked by another program; try again");
    } else if (s_mode == DSD_MANAGED_NO_LOCKS && s_no_right) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "read-only: this user may not write there (%s)",
                     strerror(s_lock_errno));
    } else if (s_mode == DSD_MANAGED_NO_LOCKS) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "read-only: its file system has no locks between programs");
    } else {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not to be changed: the lock between programs failed (%s)",
                     strerror(s_mode == DSD_MANAGED_BROKEN ? s_lock_errno : errno));
    }
    return status;
}

/* The path of @p below, a name as a lease has it. */
static int
managed_path(char* out, const char* below) {
    const int n = DSD_SNPRINTF(out, MANAGED_PATH_MAX, "%s/%s", s_config_dir, below);
    if (n <= 0 || n >= MANAGED_PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
#ifdef _WIN32
    for (char* p = out + strlen(s_config_dir); *p != '\0'; p++) {
        *p = (char)(*p == '/' ? '\\' : *p);
    }
#endif
    return 0;
}

/* ---- which file a path is ---- */

typedef struct {
    int root;                    /* where it lies */
    char name[MANAGED_PATH_MAX]; /* below the config folder, as a lease names it: with '/' on every system */
    dsd_file_object_t file;
    int there; /* 1: file is set; 0: nothing is there; -1: cannot be told */
    int error; /* ROOT_UNKNOWN: why */
} managed_target;

static int
managed_look(const char* path, dsd_file_object_t* file) {
    if (dsd_path_object(path, file) == 0) {
        return 1;
    }
    return (errno == ENOENT || errno == ENOTDIR) ? 0 : -1;
}

static int
managed_is_sep(char c) {
    return c != '\0' && strchr(MANAGED_SEPS, c) != NULL;
}

/* Where the last name in the first @p len characters of @p path begins. */
static size_t
managed_leaf(const char* path, size_t len) {
    while (len > 0U && !managed_is_sep(path[len - 1U])) {
        len--;
    }
    return len;
}

/* @p len without the separators at the end of @p path. The one that makes a top folder stays. */
static size_t
managed_trim(const char* path, size_t len) {
    while (len > 1U && managed_is_sep(path[len - 1U])
#ifdef _WIN32
           && path[len - 2U] != ':'
#endif
    ) {
        len--;
    }
    return len;
}

/* Whether a name is "", "." or "..", which name no file of their own. */
static int
managed_is_dots(const char* name, size_t len) {
    return len == 0U || (name[0] == '.' && (len == 1U || (len == 2U && name[1] == '.')));
}

/* Split @p path behind the folders that are there: @p dir receives those, resolved, and the rest is returned, "" when
   the path ends in one. NULL with errno when that cannot be told. */
static const char*
managed_split(char* path, char* dir) {
    size_t end = managed_trim(path, strlen(path));
    path[end] = '\0';
    size_t leaf = managed_leaf(path, end);
    if (managed_is_dots(path + leaf, end - leaf)) {
        return dsd_path_canonical(path, dir, MANAGED_PATH_MAX) == 0 ? path + end : NULL;
    }
    for (;;) {
        char above[MANAGED_PATH_MAX] = ".";
        if (leaf > 0U) {
            DSD_SNPRINTF(above, sizeof above, "%.*s", (int)leaf, path);
        }
        if (dsd_path_canonical(above, dir, MANAGED_PATH_MAX) == 0) {
            dir[managed_trim(dir, strlen(dir))] = '\0';
            return path + leaf;
        }
        if (errno != ENOENT && errno != ENOTDIR) {
            return NULL;
        }
        /* That folder is not there. A link to nowhere is, and what is behind ".." of a missing one is anybody's guess. */
        end = managed_trim(path, leaf);
        above[end] = '\0';
        leaf = managed_leaf(path, end);
        if (managed_is_dots(path + leaf, end - leaf) || dsd_path_exists_nofollow(above) != 0) {
            errno = ENOENT;
            return NULL;
        }
    }
}

/* Name @p out: a root, what follows it in the folders that are there, and what follows those. The root, or ROOT_UNKNOWN
   with errno. */
static int
managed_name(managed_target* out, int root, const char* below, const char* rest) {
    char text[2 * MANAGED_PATH_MAX];
    DSD_SNPRINTF(text, sizeof text, "%s/%s/%s", k_roots[root], below, rest);
    size_t n = 0;
    for (const char* p = text; *p != '\0'; p++) {
        const char c = (char)(managed_is_sep(*p) ? '/' : *p);
        if (c == '/' && n > 0U && out->name[n - 1U] == '/') {
            continue;
        }
        if (n + 1U == sizeof out->name) {
            errno = ENAMETOOLONG;
            return ROOT_UNKNOWN;
        }
        out->name[n++] = c;
    }
    n -= (n > 0U && out->name[n - 1U] == '/') ? 1U : 0U;
    out->name[n] = '\0';
    return root;
}

/* The managed folders and the lock file, by themselves. */
typedef struct {
    dsd_file_object_t file[ROOT_COUNT];
    int there[ROOT_COUNT];
} managed_roots;

static int
managed_roots_look(managed_roots* roots) {
    for (int r = 0; r < ROOT_COUNT; r++) {
        char path[MANAGED_PATH_MAX];
        roots->there[r] = managed_path(path, k_roots[r]) == 0 ? managed_look(path, &roots->file[r]) : -1;
        if (roots->there[r] < 0) {
            return -1;
        }
    }
    return 0;
}

static int
managed_root_is(const managed_roots* roots, const dsd_file_object_t* file) {
    /* From the last: should two be one folder, what nobody may change counts. */
    int r = ROOT_COUNT - 1;
    while (r >= 0 && !(roots->there[r] == 1 && dsd_file_object_same(file, &roots->file[r]) == 1)) {
        r--;
    }
    return r >= 0 ? r : ROOT_NONE;
}

/* The root @p rest, a path in the config folder, begins with, there or not. */
static int
managed_root_named(const char* rest) {
    int r = 0;
    for (; r < ROOT_COUNT; r++) {
        const size_t len = strlen(k_roots[r]);
        if (dsd_strncasecmp(rest, k_roots[r], len) == 0 && (rest[len] == '\0' || managed_is_sep(rest[len]))) {
            return r;
        }
    }
    return ROOT_NONE;
}

/* Which root @p path is or lies in, told by the folders themselves, so that a link, a mount or another case of a name
   leads to the same answer; @p dir and @p rest are managed_split()'s. Names @p out. ROOT_UNKNOWN with errno. */
static int
managed_root_of(const char* path, const char* dir, const char* rest, managed_target* out) {
    managed_roots roots;
    dsd_file_object_t config;
    dsd_file_object_t here;
    out->there = managed_look(path, &out->file);
    if (managed_roots_look(&roots) != 0 || managed_look(s_config_dir, &config) != 1 || managed_look(dir, &here) != 1) {
        return ROOT_UNKNOWN;
    }
    int root = out->there == 1 ? managed_root_is(&roots, &out->file) : ROOT_NONE;
    if (root != ROOT_NONE) {
        return managed_name(out, root, "", "");
    }
    root = dsd_file_object_same(&here, &config) == 1 ? managed_root_named(rest) : ROOT_NONE;
    if (root != ROOT_NONE) {
        return managed_name(out, root, "", rest + strlen(k_roots[root]));
    }
    char at[MANAGED_PATH_MAX];
    DSD_SNPRINTF(at, sizeof at, "%s", dir);
    size_t len = strlen(at);
    while (len > 0U) {
        root = managed_look(at, &here) == 1 ? managed_root_is(&roots, &here) : ROOT_NONE;
        if (root != ROOT_NONE) {
            return managed_name(out, root, dir + len, rest);
        }
        const size_t up = managed_trim(at, managed_leaf(at, len));
        len = up < len ? up : 0U;
        at[len] = '\0';
    }
    return ROOT_NONE;
}

/* How a path is meant: as it stands, or as a function that opens a file for the user expands it (~, $NAME). */
typedef enum { AS_WRITTEN, AS_OPENED } managed_spelling;

/* Whether @p requested names a managed file or a profile, or may, and which. 1 or 0. */
static int
managed_target_of(const char* requested, managed_spelling spelling, managed_target* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    if (requested == NULL || requested[0] == '\0') {
        return 0;
    }
    if (strncmp(requested, DSD_MANAGED_PROFILE, sizeof DSD_MANAGED_PROFILE - 1U) == 0) {
        out->root = ROOT_PROFILE;
        DSD_SNPRINTF(out->name, sizeof out->name, "%s", requested);
        return 1;
    }
    char path[MANAGED_PATH_MAX];
    char dir[MANAGED_PATH_MAX];
    int known = 0;
    if (spelling == AS_OPENED) {
        known = dsd_path_expand_user(requested, path, sizeof path) == 0;
    } else {
        known = strlen(requested) < sizeof path;
        DSD_SNPRINTF(path, sizeof path, "%s", requested);
        errno = ENAMETOOLONG;
    }
    const char* rest = known ? managed_split(path, dir) : NULL;
    out->root = rest != NULL ? managed_root_of(path, dir, rest, out) : ROOT_UNKNOWN;
    /* A link elsewhere may lead to a managed file, and what is opened is that. A writer replaces the link. Not on
       Windows, where dsd_path_canonical() leaves a link as it is. */
    dsd_path_type type;
    char real[MANAGED_PATH_MAX];
    if (out->root == ROOT_NONE && spelling == AS_OPENED && dsd_path_type_nofollow(path, &type) == 1
        && type == DSD_PATH_TYPE_LINK) {
        if (dsd_path_canonical(path, real, sizeof real) == 0) {
            rest = managed_split(real, dir);
            out->root = rest != NULL ? managed_root_of(real, dir, rest, out) : ROOT_UNKNOWN;
        } else if (errno != ENOENT && errno != ENOTDIR) {
            out->root = ROOT_UNKNOWN; /* it leads somewhere, but nobody can say where */
        }
    }
    out->error = errno;
    return out->root != ROOT_NONE;
}

/* ---- the leases of the others ---- */

static int
managed_slot_path(char* out, int number, const char* rest) {
    char below[64];
    DSD_SNPRINTF(below, sizeof below, "%s/%02d%s", k_roots[ROOT_SESSIONS], number, rest);
    return managed_path(out, below);
}

static int
managed_lease_path(char* out, int number) {
    return managed_slot_path(out, number, "/files");
}

/* Whether the first @p len characters of two lease names are alike, whatever the case and the separator: on a file system
   that tells them apart this can only refuse too much. */
static int
managed_names_alike(const char* a, const char* b, size_t len) {
    size_t i = 0;
    while (i < len && a[i] != '\0'
           && tolower((unsigned char)(a[i] == '\\' ? '/' : a[i]))
                  == tolower((unsigned char)(b[i] == '\\' ? '/' : b[i]))) {
        i++;
    }
    return i == len;
}

/* Whether the lease entry @p entry names @p target or, when that is a folder, something in it. What cannot be told
   counts as yes. */
static int
managed_entry_is(const char* entry, const managed_target* target) {
    if (target->root == ROOT_ANYTHING) {
        return 1;
    }
    const size_t len = strlen(target->name);
    if (target->root == ROOT_PROFILE || strncmp(entry, DSD_MANAGED_PROFILE, sizeof DSD_MANAGED_PROFILE - 1U) == 0) {
        return strcmp(entry, target->name) == 0;
    }
    if (managed_names_alike(entry, target->name, len)
        && (entry[len] == '\0' || entry[len] == '/' || entry[len] == '\\')) {
        return 1;
    }
    char path[MANAGED_PATH_MAX];
    dsd_file_object_t file;
    const int there = managed_path(path, entry) == 0 ? managed_look(path, &file) : -1;
    if (there == 0 || target->there == 0) {
        return 0; /* one of the two is absent, and their names differ */
    }
    return there < 0 || target->there < 0 || dsd_file_object_same(&file, &target->file) != 0;
}

/* The lease at @p path whole, for free(), with its length; NULL when it cannot be read or is none. */
static char*
managed_lease_read(const char* path, size_t* size) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    char* text = NULL;
    dsd_stat_t st;
    if (dsd_fstat(dsd_fileno(fp), &st) == 0 && st.st_size >= 2 && st.st_size <= MANAGED_LEASE_MAX) {
        *size = (size_t)st.st_size;
        text = (char*)malloc(*size);
    }
    if (text != NULL && (fread(text, 1U, *size, fp) != *size || text[*size - 1U] != '\0' || text[*size - 2U] != '\0')) {
        free(text); /* cut short: it does not end in an empty name */
        text = NULL;
    }
    (void)fclose(fp);
    return text;
}

/* Whether the lease @p text, for free(), names one of @p targets, saying whose it is. NULL is one nobody can read. */
static int
managed_lease_text_names(char* text, size_t size, const managed_target* targets, size_t count) {
    if (text == NULL) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "in use by another program");
        return 1;
    }
    int named = 0;
    const char* const end = text + size - 1; /* the last NUL */
    for (const char* entry = text + strlen(text) + 1U; !named && entry < end; entry += strlen(entry) + 1U) {
        if (strcmp(entry, MANAGED_EVERY_FILE) == 0) {
            DSD_SNPRINTF(t_refusal, sizeof t_refusal, "in use by the %.60s, which is starting; try again", text);
            named = 1;
        }
        for (size_t i = 0; !named && i < count; i++) {
            if (managed_entry_is(entry, &targets[i])) {
                DSD_SNPRINTF(t_refusal, sizeof t_refusal, "in use by the %.60s", text);
                named = 1;
            }
        }
    }
    free(text);
    return named;
}

/* The same for the lease of the program in slot @p number. */
static int
managed_lease_names(int number, const managed_target* targets, size_t count) {
    char path[MANAGED_PATH_MAX];
    size_t size = 0;
    char* text = managed_lease_path(path, number) == 0 ? managed_lease_read(path, &size) : NULL;
    return managed_lease_text_names(text, size, targets, count);
}

/* Whether another program uses one of @p targets, or may; with none, whether another one runs. With the lock between the
   programs held. A slot is tried, never waited for: only its holder and somebody who asks this ever lock it, and both hold that lock. */
static int
managed_used_by_others(const managed_target* targets, size_t count) {
    dsd_mutex_lock(&s_mu);
    const int own = s_slot != NULL ? s_slot_number : 0;
    dsd_mutex_unlock(&s_mu);
    for (int number = 1; number <= MANAGED_SLOTS; number++) {
        char path[MANAGED_PATH_MAX];
        if (number == own || managed_slot_path(path, number, ".lock") != 0 || dsd_path_exists_nofollow(path) == 0) {
            continue;
        }
        dsd_file_lock* slot = NULL;
        const dsd_file_lock_status status = dsd_file_lock_take(path, 0, 0U, &slot);
        dsd_file_lock_release(slot);
        if (status != DSD_FILE_LOCK_OK && (count == 0U || managed_lease_names(number, targets, count))) {
            return 1;
        }
    }
    return 0;
}

/* ---- the lock between the programs ---- */

int
dsd_managed_is_decoding(void) {
    if (s_mode == DSD_MANAGED_UNSHARED) {
        return 0;
    }
    dsd_mutex_lock(&s_mu);
    const int decoding = s_running && s_session != 0U && t_session == s_session;
    dsd_mutex_unlock(&s_mu);
    return decoding;
}

int
dsd_managed_has_slot(void) {
    managed_refusal_forget();
    if (s_mode == DSD_MANAGED_UNSHARED) {
        return 0;
    }
    dsd_mutex_lock(&s_mu);
    const int has_slot = s_slot != NULL;
    if (!has_slot && (s_mode == DSD_MANAGED_NO_LOCKS || s_mode == DSD_MANAGED_BROKEN)) {
        (void)managed_refuse(DSD_MANAGED_REFUSED); /* nobody has one there */
    } else if (!has_slot) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not protected: %s", s_no_slot);
    }
    dsd_mutex_unlock(&s_mu);
    return has_slot;
}

static dsd_managed_status
managed_lock_until(int shared, uint64_t deadline_ns, dsd_file_lock** lock) {
    char path[MANAGED_PATH_MAX];
    const int decoding = dsd_managed_is_decoding();
    errno = ENAMETOOLONG;
    const dsd_file_lock_status status = managed_path(path, "library.lock") == 0
                                            ? dsd_file_lock_take(path, shared, decoding ? 0U : deadline_ns, lock)
                                            : DSD_FILE_LOCK_FAILED;
    if (status == DSD_FILE_LOCK_OK) {
        return DSD_MANAGED_OK;
    }
    return managed_refuse(status == DSD_FILE_LOCK_BUSY ? DSD_MANAGED_BUSY : DSD_MANAGED_REFUSED);
}

/* Take it: a try on the thread that decodes, up to a second elsewhere. */
static dsd_managed_status
managed_lock(dsd_file_lock** lock) {
    return managed_lock_until(0, dsd_realtime_mono_ns() + MANAGED_WAIT_NS, lock);
}

dsd_managed_status
dsd_managed_lock(int shared, uint64_t deadline_ns, dsd_file_lock** lock) {
    *lock = NULL;
    managed_refusal_forget();
    if (s_mode == DSD_MANAGED_UNSHARED) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not shared by this program");
        return DSD_MANAGED_REFUSED;
    }
    if (s_mode != DSD_MANAGED_SHARED) {
        return shared ? DSD_MANAGED_OK : managed_refuse(DSD_MANAGED_REFUSED);
    }
    return managed_lock_until(shared, deadline_ns, lock);
}

/* Those of @p paths that are managed, for free(); *@p out is NULL when none is. 0, or -1 without memory. */
static int
managed_targets_of(const char* const* paths, size_t count, managed_spelling spelling, managed_target** out,
                   size_t* out_count) {
    *out = NULL;
    *out_count = 0;
    managed_target* targets = count > 0U ? (managed_target*)calloc(count, sizeof *targets) : NULL;
    if (targets == NULL) {
        return count > 0U ? -1 : 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (managed_target_of(paths[i], spelling, &targets[n])) {
            n++;
        }
    }
    if (n == 0U) {
        free(targets);
        return 0;
    }
    *out = targets;
    *out_count = n;
    return 0;
}

/* Whether @p target is the folder for changes of the imports, or in it. */
static int
managed_is_staging(const managed_target* target) {
    const size_t len = sizeof MANAGED_STAGING - 1U;
    return target->root == ROOT_IMPORTS && managed_names_alike(target->name, MANAGED_STAGING, len)
           && (target->name[len] == '\0' || target->name[len] == '/');
}

/* Say why where @p target is cannot be told. */
static void
managed_refuse_unknown(const managed_target* target) {
    DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not to be told from a managed file (%s)", strerror(target->error));
}

/* Whether @p targets may be changed by nobody: what is not known, what the programs' own order rests on, and what the
   mode forbids, since a lock that fails is never replaced by the mutex. Says so. */
static int
managed_forbidden(const managed_target* targets, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const int root = targets[i].root;
        if (root == ROOT_UNKNOWN) {
            managed_refuse_unknown(&targets[i]);
            return 1;
        }
        if (root == ROOT_SESSIONS || root == ROOT_LOCK || managed_is_staging(&targets[i])) {
            DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not to be changed: programs that run keep their files there");
            return 1;
        }
        if (s_mode != DSD_MANAGED_SHARED) {
            (void)managed_refuse(DSD_MANAGED_REFUSED);
            return 1;
        }
    }
    return 0;
}

dsd_managed_status
dsd_managed_claim(const char* const* paths, size_t count, dsd_file_lock** claim) {
    *claim = NULL;
    managed_refusal_forget();
    if (s_mode == DSD_MANAGED_UNSHARED) {
        return DSD_MANAGED_OK;
    }
    managed_target* targets = NULL;
    size_t managed = 0;
    if (managed_targets_of(paths, count, AS_WRITTEN, &targets, &managed) != 0) {
        errno = ENOMEM;
        return managed_refuse(DSD_MANAGED_REFUSED);
    }
    dsd_managed_status status = DSD_MANAGED_OK;
    if (managed_forbidden(targets, managed)) {
        status = DSD_MANAGED_REFUSED;
    } else if (managed > 0U && s_mode == DSD_MANAGED_SHARED) {
        status = managed_lock(claim);
    }
    if (*claim != NULL && managed_used_by_others(targets, managed)) {
        dsd_file_lock_release(*claim);
        *claim = NULL;
        status = DSD_MANAGED_IN_USE;
    }
    free(targets);
    return status;
}

/* ---- this program's lease ---- */

/* The entry of @p name, or NULL. With s_mu held. */
static managed_entry*
managed_entry_find(const char* name) {
    for (size_t i = 0; i < s_entry_count; i++) {
        if (strcmp(s_entries[i].name, name) == 0) {
            return &s_entries[i];
        }
    }
    return NULL;
}

/* The entry of @p name, made if there is none; NULL without memory. With s_mu held. */
static managed_entry*
managed_entry_get(const char* name) {
    managed_entry* entry = managed_entry_find(name);
    if (entry != NULL) {
        return entry;
    }
    if (s_entry_count == s_entry_capacity) {
        const size_t capacity = s_entry_capacity > 0U ? 2U * s_entry_capacity : 16U;
        managed_entry* grown = (managed_entry*)realloc(s_entries, capacity * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        s_entries = grown;
        s_entry_capacity = capacity;
    }
    char* copy = dsd_strdup(name);
    if (copy == NULL) {
        return NULL;
    }
    entry = &s_entries[s_entry_count++];
    DSD_MEMSET(entry, 0, sizeof *entry);
    entry->name = copy;
    entry->serial = ++s_entry_serial;
    return entry;
}

/* Drop the entries nothing holds. With s_mu held. */
static void
managed_entries_sweep(void) {
    size_t kept = 0;
    for (size_t i = 0; i < s_entry_count; i++) {
        managed_entry* entry = &s_entries[i];
        if (entry->used || entry->reserved > 0U) {
            s_entries[kept++] = *entry;
            continue;
        }
        s_stale = 1;
        free(entry->name);
    }
    s_entry_count = kept;
}

/* The lease as the list and "*" have it now, for free(). With s_mu held. */
static char*
managed_lease_text(size_t* size) {
    size_t need = strlen(s_program) + 1U + (s_every_file ? sizeof MANAGED_EVERY_FILE : 0U) + 1U;
    for (size_t i = 0; i < s_entry_count; i++) {
        need += strlen(s_entries[i].name) + 1U;
    }
    char* text = (char*)calloc(need, 1U);
    if (text == NULL) {
        return NULL;
    }
    char* at = text;
    at += DSD_SNPRINTF(at, need, "%s", s_program) + 1;
    if (s_every_file) {
        at += DSD_SNPRINTF(at, sizeof MANAGED_EVERY_FILE, "%s", MANAGED_EVERY_FILE) + 1;
    }
    for (size_t i = 0; i < s_entry_count; i++) {
        const size_t len = strlen(s_entries[i].name) + 1U;
        DSD_MEMCPY(at, s_entries[i].name, len);
        at += len;
    }
    *size = need;
    return text;
}

int
dsd_managed_in_use(const char* const* paths, size_t count) {
    managed_refusal_forget();
    if (s_mode == DSD_MANAGED_UNSHARED) {
        return 0;
    }
    managed_target* targets = NULL;
    size_t managed = 0;
    if (managed_targets_of(paths, count, AS_WRITTEN, &targets, &managed) != 0) {
        errno = ENOMEM;
        (void)managed_refuse(DSD_MANAGED_REFUSED);
        return 1;
    }
    int used = managed_forbidden(targets, managed);
    if (!used && managed > 0U) {
        size_t size = 0;
        dsd_mutex_lock(&s_mu);
        char* own = managed_lease_text(&size);
        dsd_mutex_unlock(&s_mu);
        t_refused_by_own = managed_lease_text_names(own, size, targets, managed);
        used = t_refused_by_own || managed_used_by_others(targets, managed);
    }
    free(targets);
    return used;
}

int
dsd_managed_anybody_uses(void) {
    managed_refusal_forget();
    if (s_mode != DSD_MANAGED_SHARED) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not shared by this program");
        return 1;
    }
    managed_target anything;
    DSD_MEMSET(&anything, 0, sizeof anything);
    anything.root = ROOT_ANYTHING;
    size_t size = 0;
    dsd_mutex_lock(&s_mu);
    char* own = managed_lease_text(&size);
    dsd_mutex_unlock(&s_mu);
    t_refused_by_own = managed_lease_text_names(own, size, &anything, 1U);
    return t_refused_by_own || managed_used_by_others(&anything, 1U);
}

/* dsd_managed_place_of(), with the name of an import in @p name. */
static dsd_managed_place
managed_place(const char* path, managed_spelling spelling, char* name, size_t size) {
    managed_target target;
    if (size == 0U) {
        return DSD_MANAGED_UNTOLD;
    }
    name[0] = '\0';
    if (s_mode == DSD_MANAGED_UNSHARED || !managed_target_of(path, spelling, &target) || target.root == ROOT_PROFILE) {
        return DSD_MANAGED_ELSEWHERE;
    }
    if (target.root == ROOT_UNKNOWN) {
        return DSD_MANAGED_UNTOLD;
    }
    if (managed_is_staging(&target) || (target.root != ROOT_IMPORTS && target.root != ROOT_LIBRARY)
        || target.name[strlen(k_roots[target.root])] != '/') {
        return DSD_MANAGED_OWN;
    }
    if (target.root == ROOT_LIBRARY) {
        return DSD_MANAGED_LIBRARY;
    }
    DSD_SNPRINTF(name, size, "%s", strlen(target.name) < size ? target.name : "");
    return name[0] != '\0' ? DSD_MANAGED_IMPORT : DSD_MANAGED_UNTOLD;
}

dsd_managed_place
dsd_managed_place_of(const char* path, int opened) {
    char name[MANAGED_PATH_MAX];
    return managed_place(path, opened ? AS_OPENED : AS_WRITTEN, name, sizeof name);
}

dsd_managed_place
dsd_managed_import_name(const char* path, char* name, size_t size) {
    return managed_place(path, AS_WRITTEN, name, size);
}

/* Put @p text in place as the lease of slot @p number. Not synced: after a power cut no program runs. */
static int
managed_lease_write(int number, const char* text, size_t size) {
    char path[MANAGED_PATH_MAX];
    char tmp[MANAGED_PATH_MAX];
    FILE* fp =
        managed_lease_path(path, number) == 0 ? dsd_fopen_private_temp_for_replace(path, tmp, sizeof tmp, "wb") : NULL;
    if (fp == NULL) {
        return -1;
    }
    const int written = fwrite(text, 1U, size, fp) == size;
    if (fclose(fp) != 0 || !written || dsd_replace_file_with_temp(tmp, path) != 0) {
        const int error = errno;
        (void)dsd_remove_file(tmp);
        errno = error;
        return -1;
    }
    return 0;
}

/* Publish the lease as it stands in slot @p number, with the lock between the programs held. 0; -1 with the old one still
   there. */
static int
managed_lease_publish_in(int number) {
    size_t size = 0;
    dsd_mutex_lock(&s_mu);
    const uint64_t newest = s_entry_serial;
    char* text = managed_lease_text(&size);
    s_stale = 0; /* an entry dropped from here on is one the file has */
    dsd_mutex_unlock(&s_mu);
    errno = ENOMEM;
    const int rc = (text != NULL && number > 0) ? managed_lease_write(number, text, size) : -1;
    const int error = errno;
    free(text);
    dsd_mutex_lock(&s_mu);
    s_stale |= rc != 0;
    for (size_t i = 0; rc == 0 && i < s_entry_count; i++) {
        s_entries[i].published |= s_entries[i].serial <= newest;
    }
    dsd_mutex_unlock(&s_mu);
    errno = error;
    return rc;
}

/* The same in this program's slot. */
static int
managed_lease_publish(void) {
    dsd_mutex_lock(&s_mu);
    const int number = s_slot != NULL ? s_slot_number : 0;
    dsd_mutex_unlock(&s_mu);
    return managed_lease_publish_in(number);
}

/* What puts a file on the lease: a load, for good, or a command on its way; in the session of @p turn alone. */
typedef struct {
    int reserve;
    uint64_t turn;
} managed_holder;

/* Whether nothing is to be written for @p targets: "*" stands for them, or the lease has each. Then each is held. */
static int
managed_hold_known(const managed_target* targets, size_t count, managed_holder by) {
    dsd_mutex_lock(&s_mu);
    int known = s_slot != NULL && by.turn == s_turn;
    for (size_t i = 0; known && i < count; i++) {
        const managed_entry* entry =
            s_every_file ? managed_entry_get(targets[i].name) : managed_entry_find(targets[i].name);
        known = entry != NULL && (s_every_file || entry->published);
    }
    for (size_t i = 0; known && i < count; i++) {
        managed_entry* entry = managed_entry_find(targets[i].name);
        if (entry != NULL) {
            entry->reserved += by.reserve ? 1U : 0U;
            entry->used |= !by.reserve;
        }
    }
    dsd_mutex_unlock(&s_mu);
    return known;
}

/* Let go of the reservation each of the first @p count @p targets has from the session of @p turn; @p used: it was
   used, and stays. The files of an ended session are off the lease already. */
static void
managed_unhold(const managed_target* targets, size_t count, uint64_t turn, int used) {
    dsd_mutex_lock(&s_mu);
    for (size_t i = 0; turn == s_turn && i < count; i++) {
        managed_entry* entry = managed_entry_find(targets[i].name);
        if (entry != NULL) {
            entry->used |= used;
            entry->reserved -= entry->reserved > 0U ? 1U : 0U;
        }
    }
    managed_entries_sweep();
    dsd_mutex_unlock(&s_mu);
}

/* Reserve @p targets while the lease is written, so that nothing else sweeps them. How many it could; none in another
   session. */
static size_t
managed_entries_add(const managed_target* targets, size_t count, uint64_t turn) {
    size_t added = 0;
    dsd_mutex_lock(&s_mu);
    while (turn == s_turn && added < count) {
        managed_entry* entry = managed_entry_get(targets[added].name);
        if (entry == NULL) {
            break;
        }
        entry->reserved++;
        added++;
    }
    dsd_mutex_unlock(&s_mu);
    return added;
}

/* Put @p targets on the lease. 0, or -1 with the refusal said. */
static int
managed_hold(const managed_target* targets, size_t count, managed_holder by) {
    if (managed_hold_known(targets, count, by)) {
        return 0;
    }
    dsd_file_lock* lock = NULL;
    if (!dsd_managed_has_slot() || managed_lock(&lock) != DSD_MANAGED_OK) {
        return -1;
    }
    const size_t added = managed_entries_add(targets, count, by.turn);
    errno = ENOMEM;
    const int rc = added == count ? managed_lease_publish() : -1;
    if (rc != 0) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not protected: the list of files in use cannot be written (%s)",
                     strerror(errno));
    }
    if (rc != 0 || !by.reserve) {
        managed_unhold(targets, added, by.turn, rc == 0);
    }
    dsd_file_lock_release(lock);
    return rc;
}

static uint64_t
managed_turn(void) {
    dsd_mutex_lock(&s_mu);
    const uint64_t turn = s_turn;
    dsd_mutex_unlock(&s_mu);
    return turn;
}

/* Whether the calling thread is the session's. */
static int
managed_on_session_thread(void) {
    if (t_session == 0U) {
        return 0;
    }
    dsd_mutex_lock(&s_mu);
    const int is = t_session == s_session;
    dsd_mutex_unlock(&s_mu);
    return is;
}

/* Whether @p targets cannot be protected at all: one is not known, or the lock fails. Says so. */
static int
managed_unusable(const managed_target* targets, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (targets[i].root == ROOT_UNKNOWN) {
            managed_refuse_unknown(&targets[i]);
            return 1;
        }
    }
    if (count > 0U && s_mode == DSD_MANAGED_BROKEN) {
        (void)managed_refuse(DSD_MANAGED_REFUSED);
        return 1;
    }
    return 0;
}

int
dsd_managed_use(const char* path) {
    if ((s_mode != DSD_MANAGED_SHARED && s_mode != DSD_MANAGED_BROKEN) || !managed_on_session_thread()) {
        return 0;
    }
    managed_target target;
    if (!managed_target_of(path, AS_OPENED, &target)) {
        return 0;
    }
    managed_refusal_forget();
    if (managed_unusable(&target, 1U) == 0
        && managed_hold(&target, 1U, (managed_holder){.reserve = 0, .turn = managed_turn()}) == 0) {
        return 1;
    }
    LOG_ERROR("'%s' cannot be used now: it is %s\n",
              path + (target.root == ROOT_PROFILE ? sizeof DSD_MANAGED_PROFILE - 1U : 0U), t_refusal);
    errno = EBUSY;
    return -1;
}

int
dsd_managed_use_profile(const char* id) {
    if (s_mode == DSD_MANAGED_UNSHARED || id == NULL || id[0] == '\0') {
        return 0;
    }
    char name[256];
    DSD_SNPRINTF(name, sizeof name, "%s%s", DSD_MANAGED_PROFILE, id);
    return dsd_managed_use(name);
}

/* What a command on its way holds, told once, so that letting go asks no file system. */
struct dsd_managed_command {
    uint64_t turn;           /* the session it was given to */
    managed_target* targets; /* on that session's lease */
    size_t count;
    int exports;
    managed_target to;
    managed_seen seen; /* what was there */
};

/* What is at @p target, a managed file. */
static managed_seen
managed_see(const char* path, const managed_target* target) {
    managed_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    seen.known = target->root != ROOT_UNKNOWN && (target->there == 0 || dsd_path_file_mark(path, &seen.mark) == 0);
    return seen;
}

/* Fill @p command. 0, or -1 with the refusal said. */
static int
managed_command_fill(dsd_managed_command* command, const char* const* paths, size_t count, const char* export_path) {
    dsd_mutex_lock(&s_mu);
    command->turn = s_turn;
    const int session = s_session != 0U;
    dsd_mutex_unlock(&s_mu);
    if (managed_targets_of(paths, count, AS_OPENED, &command->targets, &command->count) != 0) {
        errno = ENOMEM;
        (void)managed_refuse(DSD_MANAGED_REFUSED);
        return -1;
    }
    command->exports = export_path != NULL && managed_target_of(export_path, AS_WRITTEN, &command->to);
    if (command->exports) {
        command->seen = managed_see(export_path, &command->to);
    }
    if (managed_unusable(command->targets, command->count)
        || managed_unusable(&command->to, command->exports ? 1U : 0U)) {
        return -1;
    }
    /* Without a session nothing runs that could use a file. */
    return (session && command->count > 0U)
               ? managed_hold(command->targets, command->count, (managed_holder){.reserve = 1, .turn = command->turn})
               : 0;
}

static void
managed_command_free(dsd_managed_command* command) {
    free(command->targets);
    free(command);
}

int
dsd_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out) {
    *out = NULL;
    managed_refusal_forget();
    if ((s_mode != DSD_MANAGED_SHARED && s_mode != DSD_MANAGED_BROKEN) || (count == 0U && export_path == NULL)) {
        return 0;
    }
    dsd_managed_command* command = (dsd_managed_command*)calloc(1U, sizeof *command);
    if (command == NULL) {
        errno = ENOMEM;
        (void)managed_refuse(DSD_MANAGED_REFUSED);
        return -1;
    }
    const int rc = managed_command_fill(command, paths, count, export_path);
    if (rc != 0 || (command->count == 0U && !command->exports)) {
        managed_command_free(command);
        return rc;
    }
    *out = command;
    return 0;
}

int
dsd_managed_command_holds(const dsd_managed_command* command) {
    return command == NULL || command->turn == managed_turn();
}

void
dsd_managed_unreserve(dsd_managed_command* command) {
    if (command != NULL) {
        managed_unhold(command->targets, command->count, command->turn, 0);
        managed_command_free(command);
    }
}

int
dsd_managed_hold_written(const char* path, dsd_managed_command** held) {
    managed_target target;
    *held = NULL;
    if ((s_mode != DSD_MANAGED_SHARED && s_mode != DSD_MANAGED_BROKEN) || !managed_on_session_thread()
        || !managed_target_of(path, AS_WRITTEN, &target)) {
        return 0;
    }
    managed_refusal_forget();
    if (managed_unusable(&target, 1U)) {
        return -1;
    }
    dsd_managed_command* command = (dsd_managed_command*)calloc(1U, sizeof *command);
    managed_target* targets = (managed_target*)malloc(sizeof *targets);
    if (command == NULL || targets == NULL) {
        free(command);
        free(targets);
        errno = ENOMEM;
        (void)managed_refuse(DSD_MANAGED_REFUSED);
        return -1;
    }
    *targets = target;
    command->targets = targets;
    command->count = 1U;
    command->turn = managed_turn();
    if (managed_hold(targets, 1U, (managed_holder){.reserve = 1, .turn = command->turn}) != 0) {
        managed_command_free(command);
        return -1;
    }
    *held = command;
    return 1;
}

void
dsd_managed_keep(dsd_managed_command* held) {
    if (held != NULL) {
        managed_unhold(held->targets, held->count, held->turn, 1);
        managed_command_free(held);
    }
}

int
dsd_managed_forbids(const char* path) {
    managed_target target;
    if (s_mode != DSD_MANAGED_NO_LOCKS && s_mode != DSD_MANAGED_BROKEN) {
        return 0;
    }
    return managed_target_of(path, AS_WRITTEN, &target) && managed_forbidden(&target, 1U);
}

void
dsd_managed_tidy(void) {
    if (s_mode != DSD_MANAGED_SHARED) {
        return;
    }
    dsd_mutex_lock(&s_mu);
    const int stale = s_stale && s_slot != NULL && !s_every_file;
    dsd_mutex_unlock(&s_mu);
    char path[MANAGED_PATH_MAX];
    dsd_file_lock* lock = NULL;
    if (stale && managed_path(path, "library.lock") == 0
        && dsd_file_lock_take(path, 0, 0U, &lock) == DSD_FILE_LOCK_OK) {
        (void)managed_lease_publish();
        dsd_file_lock_release(lock);
    }
}

/* ---- the slot, and what is made in it ---- */

static int
managed_dir_path(char* out, int number, int n) {
    char rest[16];
    DSD_SNPRINTF(rest, sizeof rest, "/%d", n);
    return managed_slot_path(out, number, rest);
}

static int
managed_remove_in(const char* name, void* user) {
    char path[MANAGED_PATH_MAX];
    const char sep = MANAGED_SEPS[sizeof MANAGED_SEPS - 2U]; /* the system's own */
    const int n = DSD_SNPRINTF(path, sizeof path, "%s%c%s", (const char*)user, sep, name);
    if (n > 0 && (size_t)n < sizeof path) {
        (void)dsd_remove_file(path);
    }
    return 0;
}

/* Whether @p name is that of a store of the library with the ending dsd_fopen_private_temp_for_replace() gives it. */
static int
managed_is_leftover(const char* name) {
    static const char* const k_stores[] = {"saved_systems.json", "scan_lists.json", "decryption_profiles.json",
                                           "settings.json", "incomplete"};
    static const char k_mark[] = ".tmp.";
    for (size_t i = 0; i < sizeof k_stores / sizeof k_stores[0]; i++) {
        const size_t len = strlen(k_stores[i]);
        if (strncmp(name, k_stores[i], len) == 0 && strncmp(name + len, k_mark, sizeof k_mark - 1U) == 0) {
            const char* const ending = name + len + sizeof k_mark - 1U;
            return strlen(ending) == 6U && strspn(ending, MANAGED_LETTERS) == 6U;
        }
    }
    return 0;
}

/* Remove what a program that was stopped left of a store it was writing. */
static int
managed_leftover_remove(const char* name, void* user) {
    return managed_is_leftover(name) ? managed_remove_in(name, user) : 0;
}

/* The same in the whole library, unless another program runs, which may be writing one now. With the lock between the
   programs held, and before this one has a thread that writes. */
static void
managed_leftovers_clean(void) {
    char dir[MANAGED_PATH_MAX];
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (managed_path(dir, k_roots[ROOT_LIBRARY]) == 0 && dsd_path_type_nofollow(dir, &type) == 1
        && type == DSD_PATH_TYPE_DIR && dsd_managed_private_dir_there(dir) == 0 && !managed_used_by_others(NULL, 0U)) {
        (void)dsd_dir_list(dir, managed_leftover_remove, dir);
    }
}

/* Whether @p name is one dsd_managed_staging_dir() gives: "01-" to "64-" and six letters. */
static int
managed_is_staging_name(const char* name) {
    if (strlen(name) != 9U || !isdigit((unsigned char)name[0]) || !isdigit((unsigned char)name[1])) {
        return 0;
    }
    const int number = (10 * (name[0] - '0')) + (name[1] - '0');
    return number >= 1 && number <= MANAGED_SLOTS && name[2] == '-' && strspn(name + 3, MANAGED_LETTERS) == 6U;
}

typedef struct {
    const char* dir;
    size_t removed;
} managed_staging_walk;

static int
managed_staging_remove(const char* name, void* user) {
    managed_staging_walk* walk = (managed_staging_walk*)user;
    char dir[MANAGED_PATH_MAX];
    char keep[MANAGED_PATH_MAX];
    const char sep = MANAGED_SEPS[sizeof MANAGED_SEPS - 2U]; /* the system's own */
    const int n = DSD_SNPRINTF(dir, sizeof dir, "%s%c%s", walk->dir, sep, name);
    const int m = DSD_SNPRINTF(keep, sizeof keep, "%s%c%s", dir, sep, DSD_MANAGED_STAGING_KEEP);
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (!managed_is_staging_name(name) || n <= 0 || (size_t)n >= sizeof dir || m <= 0 || (size_t)m >= sizeof keep
        || dsd_path_type_nofollow(dir, &type) != 1 || type != DSD_PATH_TYPE_DIR
        || dsd_path_exists_nofollow(keep) != 0) {
        return 0;
    }
    if (dsd_remove_tree(dir) == 0) {
        walk->removed++;
    } else {
        LOG_WARN("WARNING: %s, left by a program that was stopped, could not be removed (%s)\n", dir, strerror(errno));
    }
    return 0;
}

/* Whether @p below, a name as a lease has it, is a folder and no link, with its path in @p out. */
static int
managed_is_own_folder(char* out, const char* below) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    return managed_path(out, below) == 0 && dsd_path_type_nofollow(out, &type) == 1 && type == DSD_PATH_TYPE_DIR;
}

/* Remove what stopped programs left of changes of the imports, unless another program runs, or this one has no slot, so
   that the next one to start does not know of it, or the imports lie elsewhere: a program with another config folder
   can have a link to the same ones, and neither knows of the other. When and with what held as
   managed_leftovers_clean(). */
static void
managed_staging_clean(void) {
    char dir[MANAGED_PATH_MAX];
    if (dsd_managed_has_slot() && managed_is_own_folder(dir, k_roots[ROOT_IMPORTS])
        && managed_is_own_folder(dir, MANAGED_STAGING) && dsd_managed_private_dir(dir) == 0
        && !managed_used_by_others(NULL, 0U)) {
        managed_staging_walk walk = {.dir = dir, .removed = 0U};
        do {
            /* Again: a file system may skip a name when others go while it lists them. */
            walk.removed = 0U;
        } while (dsd_dir_list_all(dir, managed_staging_remove, &walk) == 0 && walk.removed > 0U);
    }
    managed_refusal_forget();
}

/* Remove the generated files of slot @p number that nobody else uses, with the lock between the programs held. What
   stays is tried again the next time. */
static void
managed_dirs_clean(int number) {
    for (int n = 1; n <= MANAGED_DIRS_MAX; n++) {
        char dir[MANAGED_PATH_MAX];
        managed_target target;
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        if (managed_dir_path(dir, number, n) != 0 || dsd_path_type_nofollow(dir, &type) != 1
            || type != DSD_PATH_TYPE_DIR) {
            continue; /* a link there is not ours, nor is what it leads to */
        }
        if (!managed_target_of(dir, AS_WRITTEN, &target) || target.root != ROOT_SESSIONS
            || managed_used_by_others(&target, 1U)) {
            continue;
        }
        /* Twice: a file system may skip a name when others go while it lists them. */
        for (int pass = 0; pass < 2; pass++) {
            (void)dsd_dir_list(dir, managed_remove_in, dir);
        }
        (void)dsd_rmdir(dir);
    }
    managed_refusal_forget();
}

/* The answer @p rc of dsd_private_dir() on @p path as the functions here give it. */
static int
managed_private_answer(const char* path, int rc) {
    static atomic_int s_said;
    if (rc == 1 && atomic_exchange(&s_said, 1) == 0) {
        LOG_WARN("WARNING: %s: this file system keeps no rights, so other users may be able to read what is in it.\n",
                 path);
    }
    return rc < 0 ? -1 : 0;
}

int
dsd_managed_private_dir(const char* path) {
    return managed_private_answer(path, dsd_private_dir(path));
}

int
dsd_managed_private_dir_there(const char* path) {
    return managed_private_answer(path, dsd_private_dir_there(path));
}

/* Take the first free slot, publish the lease as it stands and clear what the last owner left, with the lock between the
   programs held. 0, or -1 with s_no_slot saying why. */
static int
managed_slot_take(void) {
    if (dsd_managed_has_slot()) {
        return 0; /* another thread of this program was first */
    }
    char path[MANAGED_PATH_MAX];
    dsd_file_lock* slot = NULL;
    dsd_file_lock_status status = DSD_FILE_LOCK_FAILED;
    int number = 0;
    if (managed_path(path, k_roots[ROOT_SESSIONS]) == 0 && dsd_managed_private_dir(path) == 0) {
        do {
            number++;
            status = managed_slot_path(path, number, ".lock") == 0 ? dsd_file_lock_take(path, 0, 0U, &slot)
                                                                   : DSD_FILE_LOCK_FAILED;
        } while (status == DSD_FILE_LOCK_BUSY && number < MANAGED_SLOTS);
    }
    int rc = -1;
    if (slot != NULL && managed_slot_path(path, number, "") == 0 && dsd_managed_private_dir(path) == 0) {
        rc = managed_lease_publish_in(number);
    }
    const int error = errno;
    if (rc == 0) {
        /* Only now: a session that ends on another thread lets go of what it finds here. */
        dsd_mutex_lock(&s_mu);
        s_slot = slot;
        s_slot_number = number;
        dsd_mutex_unlock(&s_mu);
        managed_dirs_clean(number);
        return 0;
    }
    char why[sizeof s_no_slot];
    if (status == DSD_FILE_LOCK_BUSY) {
        DSD_SNPRINTF(why, sizeof why, "%d programs run already", MANAGED_SLOTS);
    } else {
        DSD_SNPRINTF(why, sizeof why, "%s cannot be used (%.60s)", k_roots[ROOT_SESSIONS], strerror(error));
    }
    dsd_mutex_lock(&s_mu);
    DSD_MEMCPY(s_no_slot, why, sizeof why);
    dsd_mutex_unlock(&s_mu);
    dsd_file_lock_release(slot);
    LOG_WARN("WARNING: Files managed by dsd-neo cannot be used: %s.\n", why);
    return -1;
}

int
dsd_managed_is_session_file(const char* path) {
    managed_target target;
    return s_mode == DSD_MANAGED_SHARED && managed_target_of(path, AS_OPENED, &target) && target.root == ROOT_SESSIONS;
}

/* What a config must not name, and where none is saved (dsd_user_config_refuse_paths()). */
static int
managed_config_refused(const char* path, int written) {
    managed_target target;
    return written ? managed_target_of(path, AS_WRITTEN, &target) : dsd_managed_is_session_file(path);
}

/* Whether the lock file at @p path failed with @p error because this user may not write there. Windows says the same of
   a folder in its place, which is something else. */
static int
managed_is_no_right(const char* path, int error) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    return (error == EACCES || error == EPERM || error == EROFS)
           && (dsd_path_type_nofollow(path, &type) != 1 || type == DSD_PATH_TYPE_FILE);
}

dsd_managed_mode
dsd_managed_share(const char* config_dir, const char* program) {
    if (s_mode != DSD_MANAGED_UNSHARED || config_dir == NULL || program == NULL || program[0] == '\0') {
        return s_mode;
    }
    (void)dsd_mutex_init(&s_mu);
    DSD_SNPRINTF(s_program, sizeof s_program, "%s", program);
    DSD_SNPRINTF(s_no_slot, sizeof s_no_slot, "another program held the lock when this one started");
    dsd_file_lock* lock = NULL;
    dsd_file_lock_status status = DSD_FILE_LOCK_FAILED;
    char path[MANAGED_PATH_MAX];
    if (dsd_path_canonical(config_dir, s_config_dir, sizeof s_config_dir) == 0
        && managed_path(path, "library.lock") == 0) {
        status = dsd_file_lock_take(path, 0, dsd_realtime_mono_ns() + MANAGED_WAIT_NS, &lock);
        s_lock_errno = errno;
        s_no_right = status == DSD_FILE_LOCK_FAILED && managed_is_no_right(path, s_lock_errno);
    } else {
        s_lock_errno = errno; /* without a folder nothing is told apart, so nothing is read either */
    }
    dsd_user_config_refuse_paths(managed_config_refused);
    if (status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_BUSY) {
        s_mode = DSD_MANAGED_SHARED;
    } else if (status == DSD_FILE_LOCK_UNSUPPORTED || s_no_right) {
        s_mode = DSD_MANAGED_NO_LOCKS;
        LOG_WARN("WARNING: %s %s: the library and the imports in it are read-only.\n", config_dir,
                 s_no_right ? "may not be written by this user" : "has no locks between programs");
    } else {
        s_mode = DSD_MANAGED_BROKEN;
        LOG_ERROR("The lock between programs failed in %s (%s): managed files are neither changed nor used.\n",
                  config_dir, strerror(s_lock_errno));
    }
    if (status == DSD_FILE_LOCK_OK) {
        (void)managed_slot_take(); /* busy: a session tries again when it begins */
        managed_leftovers_clean();
        managed_staging_clean();
    }
    dsd_file_lock_release(lock);
    return s_mode;
}

int
dsd_managed_take_slot(uint64_t deadline_ns) {
    dsd_file_lock* lock = NULL;
    if (dsd_managed_has_slot()) {
        return 1;
    }
    if (s_mode != DSD_MANAGED_SHARED || managed_lock_until(0, deadline_ns, &lock) != DSD_MANAGED_OK) {
        return 0;
    }
    (void)managed_slot_take();
    dsd_file_lock_release(lock);
    return dsd_managed_has_slot();
}

/* ---- the session ---- */

/* Forget what the last session used and chose. With s_mu held. */
static void
managed_session_clear(void) {
    for (size_t i = 0; i < s_entry_count; i++) {
        free(s_entries[i].name);
    }
    s_entry_count = 0;
    for (size_t i = 0; i < s_choice_count; i++) {
        free(s_choices[i].name);
    }
    free(s_choices);
    s_choices = NULL;
    s_choice_count = 0;
    s_running = 0;
    s_every_file = 0;
}

/* Number the session anew, for the calling thread alone. With s_mu held. */
static void
managed_session_adopt(void) {
    s_sessions_begun += s_sessions_begun == UINT_MAX ? 2U : 1U;
    s_session = s_sessions_begun;
    t_session = s_session;
}

/* Publishes that every file is used, with the lock held. 0, or -1 with the refusal. */
static int
managed_every_file_publish(void) {
    if (managed_slot_take() != 0) {
        (void)dsd_managed_has_slot(); /* says why not */
        return -1;
    }
    dsd_mutex_lock(&s_mu);
    s_every_file = 1;
    dsd_mutex_unlock(&s_mu);
    if (managed_lease_publish() == 0) {
        return 0;
    }
    DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not protected: what is used cannot be written (%s)", strerror(errno));
    dsd_mutex_lock(&s_mu);
    s_every_file = 0;
    dsd_mutex_unlock(&s_mu);
    return -1;
}

/* dsd_managed_session_begin(), until @p deadline_ns. */
static int
managed_session_begin_until(uint64_t deadline_ns) {
    managed_refusal_forget();
    if (s_mode != DSD_MANAGED_SHARED && s_mode != DSD_MANAGED_BROKEN) {
        return 0;
    }
    dsd_mutex_lock(&s_mu);
    const int begun = s_session != 0U;
    if (!begun) {
        s_turn++;
        managed_session_clear();
    }
    managed_session_adopt();
    const int wide = s_every_file;
    dsd_mutex_unlock(&s_mu);
    if (s_mode == DSD_MANAGED_BROKEN || wide) {
        return 0;
    }
    if (begun) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not protected as a whole");
        return -1;
    }
    dsd_file_lock* lock = NULL;
    if (managed_lock_until(0, deadline_ns, &lock) != DSD_MANAGED_OK) {
        return -1; /* each file asks for the lock itself then */
    }
    const int rc = managed_every_file_publish();
    dsd_file_lock_release(lock);
    return rc;
}

int
dsd_managed_session_begin(void) {
    return managed_session_begin_until(dsd_realtime_mono_ns() + MANAGED_WAIT_NS);
}

int
dsd_managed_session_try_begin(uint64_t wait_ns) {
    dsd_mutex_lock(&s_mu);
    const int begun = s_session != 0U;
    dsd_mutex_unlock(&s_mu);
    const int rc = managed_session_begin_until(dsd_realtime_mono_ns() + wait_ns);
    if (rc != 0 && !begun) { /* nothing of it is on the lease, so no lock is needed to take it back */
        dsd_mutex_lock(&s_mu);
        s_turn++;
        s_session = 0U;
        managed_session_clear();
        dsd_mutex_unlock(&s_mu);
    }
    return rc;
}

int
dsd_managed_session_narrow(void) {
    if (s_mode != DSD_MANAGED_SHARED) {
        return 0;
    }
    dsd_mutex_lock(&s_mu);
    const int wide = s_every_file;
    dsd_mutex_unlock(&s_mu);
    dsd_file_lock* lock = NULL;
    if (!wide) {
        return 0;
    }
    if (managed_lock(&lock) != DSD_MANAGED_OK) {
        return -1;
    }
    dsd_mutex_lock(&s_mu);
    s_every_file = 0; /* a file reserved from here on waits for the lock */
    dsd_mutex_unlock(&s_mu);
    const int rc = managed_lease_publish();
    if (rc != 0) {
        DSD_SNPRINTF(t_refusal, sizeof t_refusal, "not to be written (%s)", strerror(errno));
        dsd_mutex_lock(&s_mu);
        s_every_file = 1;
        dsd_mutex_unlock(&s_mu);
    }
    dsd_file_lock_release(lock);
    return rc;
}

void
dsd_managed_session_running(int on) {
    if (s_mode == DSD_MANAGED_SHARED) {
        dsd_mutex_lock(&s_mu);
        s_running = on;
        dsd_mutex_unlock(&s_mu);
    }
}

void
dsd_managed_session_end(void) {
    if (s_mode != DSD_MANAGED_SHARED && s_mode != DSD_MANAGED_BROKEN) {
        return;
    }
    dsd_mutex_lock(&s_mu);
    const int begun = s_session != 0U;
    s_turn += begun ? 1U : 0U;
    s_session = 0U;
    s_running = 0;
    dsd_mutex_unlock(&s_mu);
    if (!begun || s_mode == DSD_MANAGED_BROKEN) {
        return;
    }
    dsd_file_lock* lock = NULL;
    const int locked = managed_lock(&lock) == DSD_MANAGED_OK;
    dsd_mutex_lock(&s_mu);
    managed_session_clear();
    const int number = s_slot != NULL ? s_slot_number : 0;
    dsd_mutex_unlock(&s_mu);
    if (locked && number > 0 && managed_lease_publish() == 0) {
        managed_dirs_clean(number);
    } else {
        dsd_mutex_lock(&s_mu);
        dsd_file_lock* slot = s_slot;
        s_slot = NULL;
        dsd_mutex_unlock(&s_mu);
        dsd_file_lock_release(slot); /* a free slot uses nothing, whatever its lease reads */
    }
    dsd_file_lock_release(lock);
}

int
dsd_managed_session_dir(char* out, size_t out_size) {
    if (s_mode != DSD_MANAGED_SHARED) {
        return -1;
    }
    dsd_mutex_lock(&s_mu);
    const int number = (s_session != 0U && s_slot != NULL) ? s_slot_number : 0;
    dsd_mutex_unlock(&s_mu);
    for (int n = 1; number > 0 && n <= MANAGED_DIRS_MAX; n++) {
        char dir[MANAGED_PATH_MAX];
        if (managed_dir_path(dir, number, n) != 0 || strlen(dir) >= out_size) {
            return -1;
        }
        if (dsd_path_exists_nofollow(dir) == 0) {
            DSD_SNPRINTF(out, out_size, "%s", dir);
            return dsd_managed_private_dir(dir);
        }
    }
    return -1;
}

int
dsd_managed_staging_dir(char* out, size_t out_size) {
    if (!dsd_managed_has_slot()) {
        errno = EBUSY;
        return -1;
    }
    dsd_mutex_lock(&s_mu);
    const int number = s_slot_number;
    dsd_mutex_unlock(&s_mu);
    char dir[MANAGED_PATH_MAX];
    char below[64];
    if (managed_path(dir, k_roots[ROOT_IMPORTS]) != 0 || (dsd_mkdir(dir, 0700) != 0 && errno != EEXIST)
        || managed_path(dir, MANAGED_STAGING) != 0 || dsd_managed_private_dir(dir) != 0) {
        return -1;
    }
    DSD_SNPRINTF(below, sizeof below, "%s/%02d-XXXXXX", MANAGED_STAGING, number);
    if (managed_path(dir, below) != 0) {
        return -1;
    }
    if (strlen(dir) >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (dsd_mkdtemp(dir) == NULL) {
        return -1;
    }
    DSD_SNPRINTF(out, out_size, "%s", dir);
    /* Where the imports are a link, a program with another config folder can clean, and does not know of this one. */
    char imports[MANAGED_PATH_MAX];
    if (managed_is_own_folder(imports, k_roots[ROOT_IMPORTS])) {
        return 0;
    }
    DSD_SNPRINTF(below, sizeof below, "%c%s", MANAGED_SEPS[sizeof MANAGED_SEPS - 2U], DSD_MANAGED_STAGING_KEEP);
    FILE* keep = NULL;
    if (strlen(dir) + strlen(below) < sizeof dir) {
        DSD_SNPRINTF(imports, sizeof imports, "%s%s", dir, below);
        keep = dsd_fopen_private(imports, "wb");
    }
    if (keep == NULL || fclose(keep) != 0) {
        const int error = errno;
        (void)dsd_remove_tree(dir);
        errno = error;
        return -1;
    }
    return 0;
}

/* ---- putting a file in place ---- */

int
dsd_managed_replace(const char* tmp, const char* path, dsd_file_object_t* expected) {
    dsd_file_object_t now;
    const int there = managed_look(path, &now);
    if (there < 0) {
        return -1;
    }
    if (there != (expected->kind != 0) || (there && dsd_file_object_same(&now, expected) != 1)) {
        return 1;
    }
    int left = 0;
    if ((there ? dsd_replace_file_with_temp(tmp, path) : dsd_rename_noreplace(tmp, path, &left)) != 0) {
        return (!there && errno == EEXIST) ? 1 : -1;
    }
    if (left) {
        (void)dsd_remove_file(tmp);
    }
    (void)dsd_path_object(path, expected);
    return 0;
}

/* The choice of @p name, or NULL. With s_mu held. */
static managed_choice*
managed_choice_find(const char* name) {
    for (size_t i = 0; i < s_choice_count; i++) {
        if (strcmp(s_choices[i].name, name) == 0) {
            return &s_choices[i];
        }
    }
    return NULL;
}

/* Keep @p seen as what is at @p name. With s_mu held. */
static void
managed_choice_set(const char* name, const managed_seen* seen) {
    managed_choice* choice = managed_choice_find(name);
    if (choice == NULL) {
        char* copy = dsd_strdup(name);
        managed_choice* grown =
            copy ? (managed_choice*)realloc(s_choices, (s_choice_count + 1U) * sizeof *grown) : NULL;
        if (grown == NULL) {
            free(copy);
            return;
        }
        s_choices = grown;
        choice = &s_choices[s_choice_count++];
        DSD_MEMSET(choice, 0, sizeof *choice);
        choice->name = copy;
    }
    choice->seen = *seen;
}

void
dsd_managed_choose(const char* path) {
    managed_target target;
    if (s_mode != DSD_MANAGED_SHARED || !managed_target_of(path, AS_WRITTEN, &target) || target.root == ROOT_UNKNOWN) {
        return;
    }
    const managed_seen seen = managed_see(path, &target);
    dsd_mutex_lock(&s_mu);
    managed_choice_set(target.name, &seen);
    dsd_mutex_unlock(&s_mu);
}

void
dsd_managed_command_runs(const dsd_managed_command* command) {
    if (command == NULL || !command->exports) {
        return;
    }
    dsd_mutex_lock(&s_mu);
    if (command->turn == s_turn) {
        managed_choice_set(command->to.name, &command->seen);
    }
    dsd_mutex_unlock(&s_mu);
}

/* dsd_managed_replace(), if what is at @p path is what @p seen says to its size and time. */
static int
managed_replace_seen(const char* tmp, const char* path, const managed_target* target, managed_seen* seen) {
    const managed_seen now = managed_see(path, target);
    const int there = now.mark.object.kind != 0;
    if (!seen->known || !now.known || there != (seen->mark.object.kind != 0)
        || (there && dsd_file_mark_same(&now.mark, &seen->mark) != 1)) {
        return 1;
    }
    const int rc = dsd_managed_replace(tmp, path, &seen->mark.object);
    if (rc == 0) {
        seen->known = dsd_path_file_mark(path, &seen->mark) == 0;
    }
    return rc;
}

int
dsd_managed_replace_chosen(const char* tmp, const char* path) {
    managed_target target;
    if (s_mode != DSD_MANAGED_SHARED || !managed_target_of(path, AS_WRITTEN, &target)) {
        return dsd_replace_file_with_temp(tmp, path) == 0 ? 0 : -1;
    }
    /* Not chosen, or not under this name: it goes where nothing is. */
    managed_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    seen.known = 1;
    dsd_mutex_lock(&s_mu);
    const managed_choice* choice = managed_choice_find(target.name);
    if (choice != NULL) {
        seen = choice->seen;
    }
    dsd_mutex_unlock(&s_mu);
    const int rc = managed_replace_seen(tmp, path, &target, &seen);
    if (rc == 0) {
        dsd_mutex_lock(&s_mu);
        managed_choice_set(target.name, &seen);
        dsd_mutex_unlock(&s_mu);
    }
    return rc;
}
