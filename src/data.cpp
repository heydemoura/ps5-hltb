// Read-only summary of console play time and PS5 trophies.
// File formats and approach from gowithme-club/ps5-playtime-tracker (MIT, see LICENSE.gowithme).
#include "data.hpp"
#include "sqlite3.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <map>
#include <string>

#ifndef QL_ROOT
#define QL_ROOT ""
#endif

static std::string slurp(const std::string& p) {
    std::string out;
    if (FILE* f = std::fopen(p.c_str(), "rb")) {
        char b[16384]; size_t n;
        while ((n = std::fread(b, 1, sizeof b, f)) > 0 && out.size() < (16u << 20)) out.append(b, n);
        std::fclose(f);
    }
    return out;
}

static uint64_t be(const std::string& d, size_t o, int n) {
    if (o > d.size() || d.size() - o < static_cast<size_t>(n)) return 0;
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = (v << 8) | static_cast<uint8_t>(d[o + i]);
    return v;
}

static std::map<std::string, long long> counters;  // app.db seconds
static std::map<std::string, std::string> names;  // titleId -> name, from app.db

static std::string esc(const std::string& in) {
    std::string o;
    for (char c : in)
        if (c == '<') o += "&lt;"; else if (c == '&') o += "&amp;"; else o += c;
    return o;
}

// Named file inside a TROPHY.UCP archive, read by offset so large archives work.
// Whitespace outside strings is removed to make the simple searches reliable.
static std::string member(const std::string& path, const char* name) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return "";
    std::string head(0x60 + 512 * 0x40, '\0'), out;
    head.resize(std::fread(&head[0], 1, head.size(), f));
    uint64_t n = be(head, 0x10, 4);
    for (uint64_t i = 0; i < n && 0x60 + (i + 1) * 0x40 <= head.size(); ++i) {
        size_t e = 0x60 + i * 0x40;
        if (std::strncmp(head.data() + e, name, 0x20)) continue;
        uint64_t off = be(head, e + 0x20, 8), len = be(head, e + 0x28, 8);
        std::string raw(len < (8u << 20) ? len : 0, '\0');
        if (raw.empty() || fseeko(f, off, SEEK_SET) || std::fread(&raw[0], 1, raw.size(), f) != raw.size()) break;
        bool in = false;
        for (size_t k = 0; k < raw.size(); ++k) {
            char c = raw[k];
            if (in && c == '\\' && k + 1 < raw.size()) { out += c; out += raw[++k]; continue; }
            if (c == '"') in = !in;
            if (in || !(c == ' ' || c == '\n' || c == '\r' || c == '\t')) out += c;
        }
        break;
    }
    std::fclose(f);
    return out;
}

// String value of the first "key":"..." at or after position from.
static std::string value(const std::string& json, const char* key, size_t from = 0) {
    std::string k = std::string("\"") + key + "\":\"", out;
    size_t a = json.find(k, from);
    if (a == std::string::npos) return out;
    for (a += k.size(); a < json.size() && json[a] != '"'; ++a) {
        if (json[a] == '\\' && a + 1 < json.size()) ++a;
        out += json[a];
    }
    return out;
}

// Game name: app.db first, then the game's own param.json, then appinfo.db.
static std::string title(const std::string& id) {
    if (names.count(id) && !names[id].empty()) return names[id];
    std::string found;
    if (id.find_first_of("/.'") == std::string::npos) {
        for (const char* dir : {"/user/appmeta/", "/user/appmeta/external/", "/user/app/"}) {
            std::string p = std::string(QL_ROOT) + dir + id + (std::strcmp(dir, "/user/app/") ? "/param.json" : "/sce_sys/param.json");
            std::string j = slurp(p);
            size_t a = j.find("\"titleName\"");
            if (a == std::string::npos) continue;
            a = j.find('"', j.find(':', a));
            for (size_t k = a + 1; a != std::string::npos && k < j.size() && j[k] != '"'; ++k) found += j[k];
            if (!found.empty()) break;
        }
        if (found.empty()) {
            sqlite3* db = nullptr;
            sqlite3_stmt* q = nullptr;
            if (sqlite3_open_v2("file:" QL_ROOT "/system_data/priv/mms/appinfo.db?immutable=1", &db,
                                SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK &&
                sqlite3_prepare_v2(db, "SELECT val FROM tbl_appinfo WHERE titleId=? AND key='TITLE'", -1, &q, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(q, 1, id.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0))
                    found = reinterpret_cast<const char*>(sqlite3_column_text(q, 0));
            }
            sqlite3_finalize(q);
            sqlite3_close(db);
        }
    }
    return names[id] = found.empty() ? id : found;
}

static std::string hours(long long sec) {
    return std::to_string(sec / 3600) + "h " + std::to_string(sec / 60 % 60) + "m";
}

// Game sessions from the system log. Read in place (about 500 MB), immutable so nothing is written.
static bool journal(Summary& s, LogFn log) {
    sqlite3* db = nullptr;
    sqlite3_stmt* q = nullptr;
    const char* uri = "file:" QL_ROOT "/system_data/priv/system_logger2/nobackup/database/sl2_log.db?immutable=1";
    const char* sql =
        "SELECT t, sum(fg), min(d), max(d) FROM (SELECT json_extract(log,'$.appTitleId') t, "
        "max(CAST(json_extract(log,'$.totalFgTime') AS INTEGER)) fg, min(created_date) d FROM tbl_log "
        "WHERE event_id='ApplicationSessionEnd' AND CASE WHEN json_valid(log) "
        "THEN json_extract(log,'$.appCategoryType') LIKE '%game%' END "
        "GROUP BY json_extract(log,'$.appSessionId'), user_id0) WHERE t IS NOT NULL GROUP BY t ORDER BY 2 DESC";
    bool ok = false;
    if (sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK &&
        sqlite3_prepare_v2(db, sql, -1, &q, nullptr) == SQLITE_OK) {
        Summary j;
        std::string first;
        int rc;
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            const char* id = reinterpret_cast<const char*>(sqlite3_column_text(q, 0));
            const char* from = reinterpret_cast<const char*>(sqlite3_column_text(q, 2));
            const char* to = reinterpret_cast<const char*>(sqlite3_column_text(q, 3));
            long long sec = sqlite3_column_int64(q, 1);
            if (!id) continue;
            if (counters.count(id) && counters[id] > sec) sec = counters[id];
            if (sec < 60) continue;
            std::string day = std::string(from ? from : "").substr(0, 10);
            if (first.empty() || day < first) first = day;
            j.seconds += sec;
            ++j.games;
            if (j.games <= 5) {
                std::string safe;
                for (char ch : title(id)) if (ch != '"' && ch != '\\' && static_cast<unsigned char>(ch) >= 32) safe += ch;
                j.top += std::string(j.games > 1 ? "," : "") + "[\"" + safe + "\",\"" + hours(sec) + "\",\"" + std::string(id).substr(0, std::string(id).find_first_of("\"\\")) + "\"]";
            }
            j.rows += "<tr><td>" + esc(title(id)) + "<br><small>last logged " +
                      esc(std::string(to ? to : "").substr(0, 10)) + "</small></td><td>" + hours(sec) + "</td></tr>";
        }
        if (rc == SQLITE_DONE && j.games) {
            s.seconds = j.seconds; s.games = j.games; s.rows = j.rows; s.since = first; s.top = j.top;
            ok = true;
        }
    }
    log("journal: %s (%u games, %llds)", ok ? "ok" : sqlite3_errmsg(db), s.games, s.seconds);
    sqlite3_finalize(q);
    sqlite3_close(db);
    return ok;
}

static void playtime(Summary& s, LogFn log) {
    std::string img = slurp(QL_ROOT "/system_data/priv/mms/app.db");
    if (img.size() < 100) { log("app.db: cannot read"); return; }
    img[18] = img[19] = 1;  // in-memory copy cannot use WAL
    sqlite3* db = nullptr;
    sqlite3_stmt *t = nullptr, *q = nullptr;
    if (sqlite3_open(":memory:", &db) == SQLITE_OK &&
        sqlite3_deserialize(db, "main", reinterpret_cast<unsigned char*>(&img[0]), img.size(), img.size(),
                            SQLITE_DESERIALIZE_READONLY) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE name LIKE 'tbl_iconinfo_%'", -1, &t, nullptr) == SQLITE_OK) {
        while (sqlite3_step(t) == SQLITE_ROW) {
            char sql[256];
            std::snprintf(sql, sizeof sql, "SELECT titleId, titleName, playedTimeOnConsole FROM \"%s\" "
                          "", reinterpret_cast<const char*>(sqlite3_column_text(t, 0)));
            if (sqlite3_prepare_v2(db, sql, -1, &q, nullptr) != SQLITE_OK) continue;
            while (sqlite3_step(q) == SQLITE_ROW) {
                const unsigned char* id = sqlite3_column_text(q, 0);
                const unsigned char* name = sqlite3_column_text(q, 1);
                long long sec = sqlite3_column_int64(q, 2);
                if (id && name) names[(const char*)id] = (const char*)name;
                if (sec <= 0) continue;
                if (id && sec > counters[(const char*)id]) counters[(const char*)id] = sec;
                s.seconds += sec;
                std::string safe;
                for (const char* c = name ? (const char*)name : "?"; *c; ++c)
                    if (*c == '<') safe += "&lt;"; else if (*c == '&') safe += "&amp;"; else safe += *c;
                s.rows += "<tr><td>" + safe + "</td><td>" + std::to_string(sec / 3600) + "h " + std::to_string(sec / 60 % 60) + "m</td></tr>";
                ++s.games;
                log("console playtime: %s \"%s\" %llds", id ? (const char*)id : "?", name ? (const char*)name : "?", sec);
            }
            sqlite3_finalize(q);
        }
        sqlite3_stmt* c = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT titleId, MAX(titleName) FROM tbl_contentinfo GROUP BY titleId", -1, &c, nullptr) == SQLITE_OK)
            while (sqlite3_step(c) == SQLITE_ROW) {
                const unsigned char* id = sqlite3_column_text(c, 0);
                const unsigned char* name = sqlite3_column_text(c, 1);
                if (id && name && names[(const char*)id].empty()) names[(const char*)id] = (const char*)name;
            }
        sqlite3_finalize(c);
    } else log("app.db: %s", sqlite3_errmsg(db));
    sqlite3_finalize(t);
    sqlite3_close(db);
}

static char grade(const std::string& conf, unsigned id) {
    char key[24];
    std::snprintf(key, sizeof key, "\"id\":\"%04u\"", id);
    // "groups" reuses the same ids ahead of the trophy list, so search only the list.
    const size_t list = conf.find("\"trophies\":[");
    size_t a = conf.find(key, list == std::string::npos ? 0 : list);
    if (a == std::string::npos) return '?';
    size_t end = conf.find("\"id\":\"", a + std::strlen(key));
    size_t g = conf.find("\"grade\":\"", a);
    return (g == std::string::npos || g >= end || g + 9 >= conf.size()) ? '?' : conf[g + 9];
}

static void trophies(Summary& s, const std::string& path, const std::string& set, LogFn log) {
    std::string raw = slurp(path), d;
    for (size_t i = 0x40; i < raw.size(); i += 0x420) d += raw.substr(i, 0x400);  // drop chunk hashes
    if (raw.compare(0, 4, "T2PD") || d.compare(0, 4, "T2TD")) { log("trophy %s: unreadable", set.c_str()); return; }
    const std::string ucp = QL_ROOT "/user/trophy2/nobackup/conf/" + set + "/TROPHY.UCP";
    const std::string conf = member(ucp, "tropconf.json");
    for (uint64_t b = 0; b < be(d, 8, 4) && b < 64; ++b) {
        size_t e = 0x30 + b * 0x20;
        uint64_t size = be(d, e + 4, 4), count = be(d, e + 12, 4), base = be(d, e + 16, 8);
        if (be(d, e, 4) != 0x800 || size < 0x20 || count > 1000) continue;
        unsigned got = 0;
        for (uint64_t i = 0; i < count; ++i) {
            size_t r = base + i * (0x10 + size);
            if (be(d, r, 4) != 0x800 || !(be(d, r + 0x14, 4) & 1)) continue;
            ++got;
            switch (grade(conf, be(d, r + 0x10, 4))) {
                case 'P': ++s.plat; break;
                case 'G': ++s.gold; break;
                case 'S': ++s.silver; break;
                case 'B': ++s.bronze; break;
                default: ++s.unknown;
            }
        }
        s.earned += got;
        std::string lang = value(conf, "defaultLanguage"), meta = member(ucp, "tropmeta_en-US.json");
        if (meta.empty() && !lang.empty()) meta = member(ucp, ("tropmeta_" + lang + ".json").c_str());
        size_t at = meta.find("\"titleMetadata\"");
        std::string name = at == std::string::npos ? "" : value(meta, "name", at);
        if (got) s.sets += "<tr><td>" + esc(name.empty() ? set : name) + "</td><td>" + std::to_string(got) + " / " +
                           std::to_string(count) + "</td></tr>";
        log("trophy %s: %u of %llu earned%s", set.c_str(), got, (unsigned long long)count, conf.empty() ? " (no grade file)" : "");
    }
}

Summary read_console(LogFn log) {
    Summary s;
    playtime(s, log);  // game names, and a fallback if the log cannot be read
    static Summary cached;
    static bool have = false;
    if (!have) have = journal(cached, log);  // once per run: the log is large
    if (have) { s.seconds = cached.seconds; s.games = cached.games; s.rows = cached.rows; s.since = cached.since; s.top = cached.top; }
    if (DIR* users = opendir(QL_ROOT "/user/home")) {
        while (dirent* u = readdir(users)) {
            if (u->d_name[0] == '.') continue;
            std::string base = std::string(QL_ROOT "/user/home/") + u->d_name + "/trophy2/nobackup/data";
            DIR* sets = opendir(base.c_str());
            if (!sets) continue;
            while (dirent* e = readdir(sets))
                if (e->d_name[0] != '.') trophies(s, base + "/" + e->d_name + "/TRPTITLE.DAT", e->d_name, log);
            closedir(sets);
        }
        closedir(users);
    }
    return s;
}
