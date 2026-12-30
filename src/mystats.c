/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Writes each game's own play history to /system_tmp for the label. Read-only on the system log. */
#include "mystats.h"
#include "sqlite3.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SL2 "file:/system_data/priv/system_logger2/nobackup/database/sl2_log.db?immutable=1"

static int put_fails, put_errno;
static char put_first[32];

static void failed(const char *id, int step) {
    if (!put_fails++) {
        put_errno = errno;
        snprintf(put_first, sizeof put_first, "%d:%s", step, id);
    }
}

/* One file for all games: /system_tmp has no room for a file per game. */
static char all[48 * 1024];
static size_t all_used;

static int put(const char *id, const char *text) {
    int n = snprintf(all + all_used, sizeof all - all_used, "@%s\n%s\n", id, text);
    if (n < 0 || (size_t)n >= sizeof all - all_used) {
        all[all_used] = 0;
        errno = ENOMEM;
        failed(id, 1);
        return 0;
    }
    all_used += (size_t)n;
    return 1;
}

static void flush_all(void) {
    const char *path = "/system_tmp/hltb-my-stats.txt";
    const char *temp = "/system_tmp/hltb-my-stats.tmp";
    FILE *f = fopen(temp, "w");
    if (!f) {
        failed("file", 2);
        return;
    }
    int bad = fwrite(all, 1, all_used, f) != all_used;
    bad |= fclose(f) != 0;
    if (bad || rename(temp, path))
        failed("file", 3);
}

static int usable(const char *id, long long sec) {
    return id && strlen(id) <= 15 && !strchr(id, '/') && sec >= 60;
}

/* Fallback: the console's own per-game counter in app.db, read from a private copy. */
static int from_appdb(char *why, size_t cap) {
    FILE *f = fopen("/system_data/priv/mms/app.db", "rb");
    long size = -1;
    unsigned char *img = NULL;
    if (f && !fseek(f, 0, SEEK_END) && (size = ftell(f)) > 100 && !fseek(f, 0, SEEK_SET))
        img = sqlite3_malloc64((sqlite3_uint64)size);
    int loaded = img && fread(img, 1, (size_t)size, f) == (size_t)size;
    if (f)
        fclose(f);
    if (!loaded) {
        sqlite3_free(img);
        snprintf(why, cap, "cannot read app.db");
        return 0;
    }
    img[18] = img[19] = 1; /* an in-memory copy cannot use WAL */
    sqlite3 *db = NULL;
    sqlite3_stmt *t = NULL, *q = NULL;
    int written = 0, tables = 0, rows = 0;
    if (sqlite3_open(":memory:", &db) == SQLITE_OK &&
        sqlite3_deserialize(db, "main", img, size, size,
                            SQLITE_DESERIALIZE_READONLY | SQLITE_DESERIALIZE_FREEONCLOSE) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE name LIKE 'tbl_iconinfo_%'", -1,
                           &t, NULL) == SQLITE_OK) {
        while (sqlite3_step(t) == SQLITE_ROW) {
            tables++;
            char sql[256];
            snprintf(sql, sizeof sql, "SELECT titleId, playedTimeOnConsole FROM \"%s\"",
                     (const char *)sqlite3_column_text(t, 0));
            if (sqlite3_prepare_v2(db, sql, -1, &q, NULL) != SQLITE_OK) {
                snprintf(why, cap, "%s", sqlite3_errmsg(db));
                continue;
            }
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *id = (const char *)sqlite3_column_text(q, 0);
                long long sec = sqlite3_column_int64(q, 1);
                if (!usable(id, sec))
                    continue;
                rows++;
                char text[64];
                snprintf(text, sizeof text, "You: %lldh %02lldm", sec / 3600, sec / 60 % 60);
                written += put(id, text);
            }
            sqlite3_finalize(q);
        }
    } else
        snprintf(why, cap, "%s", sqlite3_errmsg(db));
    if (!why[0])
        snprintf(why, cap, "tables=%d rows=%d", tables, rows);
    sqlite3_finalize(t);
    sqlite3_close(db);
    return written;
}

int hltb_mystats_export(char *why, size_t cap) {
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    char app[160] = {0}, journal[200] = {0};
    int written = 0, rows = 0, rc = 0;
    put_fails = put_errno = 0;
    put_first[0] = 0;
    all_used = 0;
    all[0] = 0;
    int base = from_appdb(app, sizeof app);
    const char *sql =
        "SELECT t, sum(fg), count(*), max(d), min(d), "
        "sum(CASE WHEN substr(d,1,10) >= date('now','-6 days') THEN fg ELSE 0 END) FROM (SELECT json_extract(log,'$.appTitleId') t, "
        "max(CAST(json_extract(log,'$.totalFgTime') AS INTEGER)) fg, max(created_date) d FROM tbl_log "
        "WHERE event_id='ApplicationSessionEnd' AND CASE WHEN json_valid(log) "
        "THEN json_extract(log,'$.appCategoryType') LIKE '%game%' END "
        "GROUP BY json_extract(log,'$.appSessionId'), user_id0) WHERE t IS NOT NULL GROUP BY t";
    /* Sorting in memory: the payload may have nowhere to put temporary files. */
    if (sqlite3_open_v2(SL2, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL) == SQLITE_OK &&
        sqlite3_exec(db, "PRAGMA temp_store=MEMORY", NULL, NULL, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            const char *id = (const char *)sqlite3_column_text(q, 0);
            long long sec = sqlite3_column_int64(q, 1);
            int sessions = sqlite3_column_int(q, 2);
            const char *last = (const char *)sqlite3_column_text(q, 3);
            if (!usable(id, sec))
                continue;
            rows++;
            const char *first = (const char *)sqlite3_column_text(q, 4);
            long long week = sqlite3_column_int64(q, 5), avg = sec / (sessions > 0 ? sessions : 1);
            char text[160];
            snprintf(text, sizeof text,
                     "You: %lldh %02lldm | %d session%s\nWeek %lldh %02lldm | avg %lldh %02lldm\n"
                     "Last %.10s | from %.10s",
                     sec / 3600, sec / 60 % 60, sessions, sessions == 1 ? "" : "s", week / 3600,
                     week / 60 % 60, avg / 3600, avg / 60 % 60, last ? last : "?", first ? first : "?");
            written += put(id, text);
        }
    }
    snprintf(journal, sizeof journal, "rc=%d rows=%d %s", rc, rows,
             rc == SQLITE_DONE ? "ok" : sqlite3_errmsg(db));
    sqlite3_finalize(q);
    sqlite3_close(db);
    flush_all();
    snprintf(why, cap, "appdb=%d (%s) journal=%d (%s) savefail=%d errno=%d first=%s", base, app,
             written, journal, put_fails, put_errno, put_first);
    return base + written;
}
