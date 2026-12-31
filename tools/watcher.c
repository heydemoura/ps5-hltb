/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Privileged background watcher: pre-fetches HLTB times on payload load, refreshes
 * entries older than 7 days, re-exports the catalog when new games are installed, and
 * waits for the next ShellUI when the current one exits (rest mode restarts it). */
#include "cache.h"
#include "catalog.h"
#include "hltb.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef HLTB_WATCHER_PID
#define HLTB_WATCHER_PID "/system_tmp/hltb-watcher.pid"
#define HLTB_WATCHER_LOG "/system_tmp/hltb-watcher.log"
#endif
#define HLTB_WATCHER_POLL_SECS 15
#define HLTB_WATCHER_REFRESH_CHECK_SECS (6 * 3600)
#define HLTB_NEGATIVE_RETRY_SECS 86400
/* A new ShellUI must stay up this long before it is safe to inject into. */
#define HLTB_WATCHER_SETTLE_SECS 30

static FILE *wlog;

void wlog_printf(const char *fmt, ...) {
    if (!wlog)
        return;
    if (ftell(wlog) > 6144) {
        fflush(wlog);
        if (!ftruncate(fileno(wlog), 0))
            fseek(wlog, 0, SEEK_SET);
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(wlog, fmt, ap);
    va_end(ap);
    fflush(wlog);
}

static int write_pid_file(pid_t self) {
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", HLTB_WATCHER_PID, (int)self);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    fprintf(f, "%d\n", (int)self);
    if (fclose(f)) {
        unlink(tmp);
        return -1;
    }
    return rename(tmp, HLTB_WATCHER_PID);
}

/* Another hltb.elf takes over by writing its own pid. */
static int watcher_owner(pid_t self) {
    FILE *f = fopen(HLTB_WATCHER_PID, "r");
    if (!f)
        return 0;
    int owner = 0;
    int got = fscanf(f, "%d", &owner);
    fclose(f);
    return got == 1 && owner == (int)self;
}

static int shellui_gone(pid_t shellui_pid) {
    return kill(shellui_pid, 0) != 0 && errno == ESRCH;
}

static int watcher_active(pid_t self, pid_t shellui_pid) {
    return access("/system_tmp/hltb-native.enable", F_OK) == 0 && !shellui_gone(shellui_pid) &&
           watcher_owner(self);
}

static time_t file_mtime(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? st.st_mtime : 0;
}

struct miss_entry {
    char id[16];
    time_t until;
};
static struct miss_entry misses[HLTB_CATALOG_MAX];
static size_t miss_count;

static int is_miss_cached(const char *id, time_t now) {
    for (size_t i = 0; i < miss_count; i++)
        if (!strcmp(misses[i].id, id))
            return now < misses[i].until;
    return 0;
}

static void record_miss(const char *id, time_t now) {
    for (size_t i = 0; i < miss_count; i++) {
        if (!strcmp(misses[i].id, id)) {
            misses[i].until = now + HLTB_NEGATIVE_RETRY_SECS;
            return;
        }
    }
    if (miss_count < HLTB_CATALOG_MAX) {
        snprintf(misses[miss_count].id, sizeof misses[miss_count].id, "%s", id);
        misses[miss_count].until = now + HLTB_NEGATIVE_RETRY_SECS;
        miss_count++;
    }
}

static int sync_all(pid_t self, pid_t shellui_pid, int reexport) {
    static struct hltb_game games[HLTB_CATALOG_MAX];
    size_t n = 0;
    if (reexport) {
        n = hltb_catalog_load(games, HLTB_CATALOG_MAX);
        if (n) {
            int rc = hltb_catalog_save("/system_tmp/hltb-catalog.bin", games, n);
            wlog_printf("catalog export count=%zu rc=%d\n", n, rc);
        }
    } else {
        n = hltb_catalog_read("/system_tmp/hltb-catalog.bin", games, HLTB_CATALOG_MAX);
        if (!n)
            n = hltb_catalog_load(games, HLTB_CATALOG_MAX);
    }
    unsigned fetched = 0, skipped = 0, failed = 0, net_errors = 0;
    for (size_t i = 0; i < n; i++) {
        if (!watcher_active(self, shellui_pid))
            return 0;
        /* Skip homebrew title IDs (PPSA99xxx). */
        if (!strncmp(games[i].id, "PPSA99", 6)) {
            skipped++;
            continue;
        }
        time_t now = time(NULL);
        if (is_miss_cached(games[i].id, now)) {
            skipped++;
            continue;
        }
        hltb_result r = {0};
        time_t exp = 0;
        int stale = 0;
        int cached = !hltb_cache_read_state(games[i].title, &r, &exp, &stale);
        if (cached && !stale) {
            skipped++;
            continue;
        }
        hltb_result fresh = {0};
        int rc = hltb_lookup(games[i].title, &fresh);
        if (!rc && fresh.main_seconds > 0) {
            int saved = hltb_cache_write(games[i].title, &fresh);
            wlog_printf("sync ok id=%s title=%s main=%u saved=%d stale=%d\n", games[i].id,
                        games[i].title, fresh.main_seconds, saved, stale);
            fetched++;
            net_errors = 0;
        } else {
            if (rc > 0) {
                record_miss(games[i].id, time(NULL));
                net_errors = 0;
            } else {
                net_errors++;
            }
            wlog_printf("sync miss id=%s title=%s rc=%d\n", games[i].id, games[i].title, rc);
            failed++;
            if (net_errors >= 3) {
                wlog_printf("sync abort: network unreachable\n");
                break;
            }
        }
        usleep(500000);
    }
    wlog_printf("sync pass total=%zu fetched=%u skipped=%u failed=%u\n", n, fetched, skipped,
                failed);
    return net_errors >= 3;
}

/* Waits for a ShellUI other than `old` to settle. Returns 0 if another watcher took over. */
pid_t hltb_watcher_next_shellui(pid_t old, pid_t (*find)(void)) {
    pid_t self = getpid(), seen = 0;
    int stable = 0;
    time_t last = time(NULL);
    while (watcher_owner(self)) {
        sleep(1);
        pid_t pid = find();
        time_t now = time(NULL);
        /* A clock jump means the console slept in between: settle again after waking. */
        if (!pid || pid == old || pid != seen || now < last || now - last > 5)
            stable = 0;
        else if (++stable >= HLTB_WATCHER_SETTLE_SECS)
            return pid;
        seen = pid;
        last = now;
    }
    return 0;
}

/* Returns 1 when ShellUI exited, 0 when annotations were disabled or another watcher took over. */
int hltb_watcher_run(pid_t shellui_pid) {
    /* Close stdio so elfldr/deploy clients receive EOF right after startup output. */
    fflush(stdout);
    fflush(stderr);
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, 0);
        dup2(devnull, 1);
        dup2(devnull, 2);
        if (devnull > 2)
            close(devnull);
    }
    pid_t self = getpid();
    if (!wlog)
        wlog = fopen(HLTB_WATCHER_LOG, "w");
    wlog_printf("watcher started pid=%d shellui=%d\n", (int)self, (int)shellui_pid);
    if (write_pid_file(self)) {
        wlog_printf("failed to write pid file\n");
        return 0;
    }
    time_t last_appdb = file_mtime("/system_data/priv/mms/app.db");
    time_t last_appmeta = file_mtime("/user/appmeta");
    time_t last_periodic = time(NULL);
    if (sync_all(self, shellui_pid, 0))
        last_periodic = time(NULL) - HLTB_WATCHER_REFRESH_CHECK_SECS + 300;
    while (watcher_active(self, shellui_pid)) {
        for (int s = 0; s < HLTB_WATCHER_POLL_SECS; s++) {
            sleep(1);
            if (!watcher_active(self, shellui_pid))
                goto out;
        }
        time_t cur_appdb = file_mtime("/system_data/priv/mms/app.db");
        time_t cur_appmeta = file_mtime("/user/appmeta");
        time_t now = time(NULL);
        if (cur_appdb != last_appdb || cur_appmeta != last_appmeta) {
            last_appdb = cur_appdb;
            last_appmeta = cur_appmeta;
            wlog_printf("metadata changed; rescanning\n");
            if (sync_all(self, shellui_pid, 1))
                last_periodic = time(NULL) - HLTB_WATCHER_REFRESH_CHECK_SECS + 300;
        } else if (now - last_periodic >= HLTB_WATCHER_REFRESH_CHECK_SECS) {
            last_periodic = now;
            if (sync_all(self, shellui_pid, 0))
                last_periodic = time(NULL) - HLTB_WATCHER_REFRESH_CHECK_SECS + 300;
        }
    }
out:;
    int gone = shellui_gone(shellui_pid) && watcher_owner(self);
    wlog_printf("watcher %s pid=%d\n", gone ? "lost shellui" : "exiting", (int)self);
    return gone;
}
