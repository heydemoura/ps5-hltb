/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <signal.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
static unsigned test_sleep(unsigned secs);
static time_t test_time(time_t *out);
static int test_kill(pid_t pid, int sig);
static int test_access(const char *path, int mode);
#define HLTB_WATCHER_PID "build/test-watcher.pid"
#define HLTB_WATCHER_LOG "build/test-watcher.log"
#define sleep test_sleep
#define time test_time
#define kill test_kill
#define access test_access
#define dup2(a, b) ((void)(a), (void)(b)) /* keep assertion output visible */
#include "../tools/watcher.c"
#include <assert.h>

static time_t clock_now = 1000;
static int slept, enabled = 1, shellui_alive = 1, die_at, disable_at, takeover_at;
static pid_t script[128];

static unsigned test_sleep(unsigned secs) {
    slept++;
    assert(slept < 1000);
    clock_now += secs;
    if (slept == die_at)
        shellui_alive = 0;
    if (slept == disable_at)
        enabled = 0;
    if (slept == takeover_at) {
        FILE *f = fopen(HLTB_WATCHER_PID, "w");
        fputs("1\n", f);
        fclose(f);
    }
    return 0;
}
static time_t test_time(time_t *out) {
    (void)out;
    return clock_now;
}
static int test_kill(pid_t pid, int sig) {
    (void)pid, (void)sig;
    errno = ESRCH;
    return shellui_alive ? 0 : -1;
}
static int test_access(const char *path, int mode) {
    (void)path, (void)mode;
    return enabled ? 0 : -1;
}
size_t hltb_catalog_load(struct hltb_game *games, size_t capacity) {
    (void)games, (void)capacity;
    return 0;
}
int hltb_catalog_save(const char *path, const struct hltb_game *games, size_t count) {
    (void)path, (void)games, (void)count;
    return 0;
}
size_t hltb_catalog_read(const char *path, struct hltb_game *games, size_t capacity) {
    (void)path, (void)games, (void)capacity;
    return 0;
}
int hltb_cache_read_state(const char *title, hltb_result *result, time_t *expires, int *stale) {
    (void)title, (void)result, (void)expires, (void)stale;
    return -1;
}
int hltb_cache_write(const char *title, const hltb_result *result) {
    (void)title, (void)result;
    return 0;
}
int hltb_lookup(const char *title, hltb_result *result) {
    (void)title, (void)result;
    return -1;
}
/* The pid found after each second; the last entry repeats. */
static pid_t find(void) {
    static const int last = sizeof script / sizeof *script - 1;
    return script[slept < last ? slept : last];
}
static pid_t suspend_find(void) {
    if (slept == 20)
        clock_now += 36000;
    return find();
}
static void fill(int from, pid_t pid) {
    for (int i = from; i < (int)(sizeof script / sizeof *script); i++)
        script[i] = pid;
}
static void reset(void) {
    slept = die_at = disable_at = takeover_at = 0;
    enabled = shellui_alive = 1;
    assert(!write_pid_file(getpid()));
}

int main(void) {
    /* ShellUI exits: the caller must reattach. */
    reset();
    die_at = 40;
    assert(hltb_watcher_run(59) == 1);
    /* Disabled, or replaced by another hltb.elf: stop. */
    reset();
    disable_at = 5;
    assert(hltb_watcher_run(59) == 0);
    reset();
    takeover_at = 5;
    assert(hltb_watcher_run(59) == 0);
    /* The old pid, a gap, a ShellUI that dies at once, then one that stays. */
    reset();
    fill(0, 59);
    fill(3, 0);
    fill(5, 120);
    fill(10, 133);
    assert(hltb_watcher_next_shellui(59, find) == 133);
    assert(slept == 10 + HLTB_WATCHER_SETTLE_SECS);
    /* Settling starts over when the console slept in between. */
    reset();
    fill(0, 133);
    assert(hltb_watcher_next_shellui(59, suspend_find) == 133);
    assert(slept >= 20 + HLTB_WATCHER_SETTLE_SECS);
    /* Replaced while waiting. */
    reset();
    fill(0, 0);
    takeover_at = 50;
    assert(hltb_watcher_next_shellui(59, find) == 0);
    unlink(HLTB_WATCHER_PID);
    unlink(HLTB_WATCHER_LOG);
    puts("watcher tests passed");
    return 0;
}
