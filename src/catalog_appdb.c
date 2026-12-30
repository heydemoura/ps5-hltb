/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Minimal read-only SQLite3 table reader for /system_data/priv/mms/app.db. */
#include "catalog.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t be16(const unsigned char *b) { return (uint16_t)((uint16_t)b[0] << 8 | b[1]); }
static uint32_t be32(const unsigned char *b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}
static int is_game_id(const char *s, size_t len) {
    return len == 9 && (!memcmp(s, "PPSA", 4) || !memcmp(s, "CUSA", 4));
}

static unsigned char *read_db(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END)) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len < 100 || (size_t)len > 32 * 1024 * 1024 || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        return NULL;
    }
    unsigned char *b = malloc((size_t)len);
    if (!b) {
        fclose(f);
        return NULL;
    }
    if (fread(b, 1, (size_t)len, f) != (size_t)len) {
        free(b);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (size_t)len;
    return b;
}

struct sq_db {
    const unsigned char *buf;
    size_t len;
    uint32_t page_size;
    uint32_t usable_size;
    uint32_t page_count;
};
struct sq_val {
    uint64_t st;
    const unsigned char *data;
    size_t len;
    int64_t iv;
};

static size_t sq_varint(const unsigned char *p, size_t avail, uint64_t *out) {
    uint64_t v = 0;
    for (size_t i = 0; i < 9 && i < avail; i++) {
        unsigned char c = p[i];
        if (i == 8) {
            *out = (v << 8) | c;
            return 9;
        }
        v = (v << 7) | (c & 0x7fu);
        if (!(c & 0x80u)) {
            *out = v;
            return i + 1;
        }
    }
    return 0;
}
static size_t sq_serial_len(uint64_t st) {
    static const size_t fixed[10] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
    if (st < 10)
        return fixed[st];
    if (st >= 12) {
        uint64_t n = (st - (st & 1u ? 13u : 12u)) / 2u;
        return n > SIZE_MAX ? SIZE_MAX : (size_t)n;
    }
    return 0;
}
static int64_t sq_signed_be(const unsigned char *p, size_t n) {
    uint64_t u = (n && (p[0] & 0x80u)) ? ~UINT64_C(0) : 0;
    for (size_t i = 0; i < n; i++)
        u = (u << 8) | p[i];
    return (int64_t)u;
}
static int sq_parse_record(const unsigned char *rec, size_t len, struct sq_val *cols,
                           size_t max_cols, size_t *out_ncols) {
    uint64_t hdr_len = 0;
    size_t pos = sq_varint(rec, len, &hdr_len);
    if (!pos || hdr_len < pos || hdr_len > len)
        return -1;
    size_t ncols = 0, data_pos = (size_t)hdr_len;
    while (pos < (size_t)hdr_len && ncols < max_cols) {
        uint64_t st = 0;
        size_t step = sq_varint(rec + pos, (size_t)hdr_len - pos, &st);
        if (!step)
            return -1;
        pos += step;
        size_t vlen = sq_serial_len(st);
        if (vlen > len - data_pos)
            return -1;
        cols[ncols].st = st;
        cols[ncols].data = rec + data_pos;
        cols[ncols].len = vlen;
        if (st >= 1 && st <= 6)
            cols[ncols].iv = sq_signed_be(rec + data_pos, vlen);
        else if (st == 8)
            cols[ncols].iv = 0;
        else if (st == 9)
            cols[ncols].iv = 1;
        else
            cols[ncols].iv = 0;
        data_pos += vlen;
        ncols++;
    }
    *out_ncols = ncols;
    return 0;
}
static int sq_is_text(const struct sq_val *v) { return v->st >= 13 && (v->st & 1u); }
static int sq_is_int(const struct sq_val *v) {
    return (v->st >= 1 && v->st <= 6) || v->st == 8 || v->st == 9;
}
static void sq_copy_str(const struct sq_val *v, char *out, size_t cap) {
    if (!cap)
        return;
    size_t n = v->len < cap - 1 ? v->len : cap - 1;
    memcpy(out, v->data, n);
    out[n] = 0;
}
static uint64_t sq_u64(const struct sq_val *v) {
    if (sq_is_int(v) && v->iv > 0)
        return (uint64_t)v->iv;
    if (sq_is_text(v) && v->len > 0 && v->len < 32) {
        char tmp[32];
        sq_copy_str(v, tmp, sizeof tmp);
        char *end = NULL;
        unsigned long long u = strtoull(tmp, &end, 10);
        if (end && !*end)
            return (uint64_t)u;
    }
    return 0;
}

typedef void (*sq_row_cb)(const struct sq_val *cols, size_t ncols, void *ctx);

static void sq_walk(const struct sq_db *db, uint32_t page_no, int depth, uint32_t *budget,
                    sq_row_cb cb, void *ctx) {
    if (!page_no || page_no > db->page_count || depth > 12 || !*budget)
        return;
    (*budget)--;
    size_t pg_off = (size_t)(page_no - 1) * db->page_size;
    if (pg_off + db->page_size > db->len)
        return;
    const unsigned char *pg = db->buf + pg_off;
    size_t hdr_off = (page_no == 1) ? 100 : 0;
    if (hdr_off + 12 > db->usable_size)
        return;
    unsigned char type = pg[hdr_off];
    uint16_t cells = be16(pg + hdr_off + 3);
    if (type == 0x05) {
        size_t ptr_off = hdr_off + 12;
        for (uint16_t i = 0; i < cells; i++) {
            if (ptr_off + (size_t)i * 2 + 2 > db->usable_size)
                break;
            uint16_t coff = be16(pg + ptr_off + (size_t)i * 2);
            if ((size_t)coff + 4 > db->usable_size)
                continue;
            sq_walk(db, be32(pg + coff), depth + 1, budget, cb, ctx);
        }
        sq_walk(db, be32(pg + hdr_off + 8), depth + 1, budget, cb, ctx);
        return;
    }
    if (type != 0x0d)
        return;
    size_t ptr_off = hdr_off + 8;
    uint32_t u = db->usable_size;
    uint32_t x = u - 35;
    uint32_t m = ((u - 12) * 32 / 255) - 23;
    for (uint16_t i = 0; i < cells; i++) {
        if (ptr_off + (size_t)i * 2 + 2 > u)
            break;
        uint16_t coff = be16(pg + ptr_off + (size_t)i * 2);
        if (coff >= u)
            continue;
        uint64_t plen = 0, rowid = 0;
        size_t s1 = sq_varint(pg + coff, u - coff, &plen);
        if (!s1 || plen == 0 || plen > 256 * 1024)
            continue;
        size_t s2 = sq_varint(pg + coff + s1, u - coff - s1, &rowid);
        if (!s2)
            continue;
        size_t p_off = coff + s1 + s2;
        uint32_t local = (uint32_t)plen;
        if (plen > x) {
            uint32_t k = m + (uint32_t)((plen - m) % (u - 4));
            local = (k <= x) ? k : m;
        }
        if (p_off + local > u)
            continue;
        unsigned char *assembled = NULL;
        const unsigned char *rec = pg + p_off;
        if (local < plen) {
            if (p_off + local + 4 > u)
                continue;
            assembled = malloc((size_t)plen);
            if (!assembled)
                continue;
            memcpy(assembled, pg + p_off, local);
            size_t copied = local;
            uint32_t ov = be32(pg + p_off + local);
            int hops = 0;
            while (copied < plen && ov && ov <= db->page_count && hops++ < 64) {
                size_t ov_off = (size_t)(ov - 1) * db->page_size;
                if (ov_off + u > db->len || u <= 4)
                    break;
                const unsigned char *opg = db->buf + ov_off;
                size_t chunk = (size_t)plen - copied;
                if (chunk > u - 4)
                    chunk = u - 4;
                memcpy(assembled + copied, opg + 4, chunk);
                copied += chunk;
                ov = be32(opg);
            }
            if (copied != plen) {
                free(assembled);
                continue;
            }
            rec = assembled;
        }
        struct sq_val cols[96];
        size_t ncols = 0;
        if (!sq_parse_record(rec, (size_t)plen, cols, 96, &ncols))
            cb(cols, ncols, ctx);
        free(assembled);
    }
}

static int find_sql_col(const char *sql, size_t len, const char *target) {
    size_t i = 0;
    while (i < len && sql[i] != '(')
        i++;
    if (i >= len)
        return -1;
    i++;
    int col = 0, depth = 0;
    size_t start = i;
    for (; i <= len; i++) {
        char c = (i < len) ? sql[i] : ')';
        if (c == '(') {
            depth++;
            continue;
        }
        if (c == ')' && depth > 0) {
            depth--;
            continue;
        }
        if ((c == ',' || c == ')') && depth == 0) {
            size_t a = start, b = i;
            while (a < b && isspace((unsigned char)sql[a]))
                a++;
            if (a < b && (sql[a] == '"' || sql[a] == '`' || sql[a] == '\'' || sql[a] == '['))
                a++;
            size_t e = a;
            while (e < b && (isalnum((unsigned char)sql[e]) || sql[e] == '_'))
                e++;
            size_t tlen = strlen(target);
            if (e - a == tlen && !memcmp(sql + a, target, tlen))
                return col;
            col++;
            start = i + 1;
            if (c == ')')
                break;
        }
    }
    return -1;
}

struct master_ctx {
    uint32_t content_root, concept_root;
    int ci_title_id, ci_title_name, ci_concept_id;
    int cm_concept_id, cm_concept_name;
};
static void on_master(const struct sq_val *cols, size_t ncols, void *arg) {
    struct master_ctx *m = arg;
    if (ncols < 5 || !sq_is_text(&cols[0]) || !sq_is_text(&cols[1]) || !sq_is_text(&cols[4]))
        return;
    if (cols[0].len != 5 || memcmp(cols[0].data, "table", 5))
        return;
    uint32_t root = (uint32_t)sq_u64(&cols[3]);
    if (!root)
        return;
    if (cols[1].len == 15 && !memcmp(cols[1].data, "tbl_contentinfo", 15)) {
        m->content_root = root;
        m->ci_title_id = find_sql_col((const char *)cols[4].data, cols[4].len, "titleId");
        m->ci_title_name = find_sql_col((const char *)cols[4].data, cols[4].len, "titleName");
        m->ci_concept_id = find_sql_col((const char *)cols[4].data, cols[4].len, "conceptId");
    } else if (cols[1].len == 19 && !memcmp(cols[1].data, "tbl_conceptmetadata", 19)) {
        m->concept_root = root;
        m->cm_concept_id = find_sql_col((const char *)cols[4].data, cols[4].len, "conceptId");
        m->cm_concept_name = find_sql_col((const char *)cols[4].data, cols[4].len, "conceptName");
    }
}

struct enrich_ctx {
    struct master_ctx *m;
    struct hltb_game *games;
    size_t count, cap;
};
static void on_contentinfo(const struct sq_val *cols, size_t ncols, void *arg) {
    struct enrich_ctx *e = arg;
    struct master_ctx *m = e->m;
    if (m->ci_title_id < 0 || (size_t)m->ci_title_id >= ncols)
        return;
    const struct sq_val *vid = &cols[m->ci_title_id];
    if (!sq_is_text(vid) || !is_game_id((const char *)vid->data, vid->len))
        return;
    char id[16];
    sq_copy_str(vid, id, sizeof id);
    uint64_t cid = (m->ci_concept_id >= 0 && (size_t)m->ci_concept_id < ncols)
                       ? sq_u64(&cols[m->ci_concept_id])
                       : 0;
    char name[512] = {0};
    if (m->ci_title_name >= 0 && (size_t)m->ci_title_name < ncols &&
        sq_is_text(&cols[m->ci_title_name]))
        sq_copy_str(&cols[m->ci_title_name], name, sizeof name);
    for (size_t i = 0; i < e->count; i++) {
        if (!strcmp(e->games[i].id, id)) {
            if (cid && !e->games[i].concept_id)
                e->games[i].concept_id = cid;
            if (*name && strcmp(name, e->games[i].title) && !*e->games[i].alias)
                snprintf(e->games[i].alias, sizeof e->games[i].alias, "%s", name);
            return;
        }
    }
    if (e->count < e->cap && *name) {
        memset(&e->games[e->count], 0, sizeof e->games[e->count]);
        strcpy(e->games[e->count].id, id);
        e->games[e->count].concept_id = cid;
        snprintf(e->games[e->count].title, sizeof e->games[e->count].title, "%s", name);
        e->count++;
    }
}
static void on_conceptmeta(const struct sq_val *cols, size_t ncols, void *arg) {
    struct enrich_ctx *e = arg;
    struct master_ctx *m = e->m;
    if (m->cm_concept_id < 0 || m->cm_concept_name < 0 ||
        (size_t)m->cm_concept_id >= ncols || (size_t)m->cm_concept_name >= ncols)
        return;
    uint64_t cid = sq_u64(&cols[m->cm_concept_id]);
    if (!cid || !sq_is_text(&cols[m->cm_concept_name]) || !cols[m->cm_concept_name].len)
        return;
    char cname[512];
    sq_copy_str(&cols[m->cm_concept_name], cname, sizeof cname);
    for (size_t i = 0; i < e->count; i++) {
        if (e->games[i].concept_id == cid && strcmp(cname, e->games[i].title))
            snprintf(e->games[i].alias, sizeof e->games[i].alias, "%s", cname);
    }
}

size_t hltb_catalog_enrich_appdb(const char *db_path, struct hltb_game *games, size_t count,
                                 size_t cap) {
    if (!db_path || !games || count > cap)
        return count;
    size_t len = 0;
    unsigned char *buf = read_db(db_path, &len);
    if (!buf)
        return count;
    if (memcmp(buf, "SQLite format 3\0", 16)) {
        free(buf);
        return count;
    }
    uint32_t ps = be16(buf + 16);
    if (ps == 1)
        ps = 65536;
    if (ps < 512 || ps > 65536 || (ps & (ps - 1)) != 0 || ps - buf[20] < 480) {
        free(buf);
        return count;
    }
    uint32_t pc = be32(buf + 28);
    if (!pc || (size_t)pc * ps > len)
        pc = (uint32_t)(len / ps);
    uint32_t max_pages = pc <= 32760 ? pc * 2 + 16 : 65536;
    struct sq_db db = {buf, len, ps, ps - buf[20], pc};
    struct master_ctx m = {0, 0, -1, -1, -1, -1, -1};
    uint32_t budget = max_pages;
    sq_walk(&db, 1, 0, &budget, on_master, &m);
    struct enrich_ctx e = {&m, games, count, cap};
    if (m.content_root) {
        budget = max_pages;
        sq_walk(&db, m.content_root, 0, &budget, on_contentinfo, &e);
    }
    if (m.concept_root) {
        budget = max_pages;
        sq_walk(&db, m.concept_root, 0, &budget, on_conceptmeta, &e);
    }
    free(buf);
    return e.count;
}
