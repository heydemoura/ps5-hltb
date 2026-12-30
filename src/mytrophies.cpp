// SPDX-License-Identifier: GPL-3.0-or-later
// Per-game trophy counts. Title to trophy set linking follows OpenPSApp (GPL-3.0-or-later);
// trophy file parsing comes from data.cpp (approach from ps5-playtime-tracker, MIT). Read-only.
#include "data.cpp"
#include "mystats.h"
#include <cerrno>
#include <cstdarg>
#include <unistd.h>
#ifdef __PROSPERO__
extern "C" {
#include <ps5/kernel.h>
}
#endif

#ifndef ROOT
#define ROOT ""
#define OUT "/system_tmp/"
#endif

static unsigned total_seen;
static std::string all;
static int no_data, absent, unreadable, save_fail, save_errno;
static char last_note[120];
static void capture(const char* fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    std::snprintf(last_note, sizeof last_note, "%s", line);
    const char* at = std::strstr(line, ": ");
    unsigned got, count;
    if (at && std::sscanf(at + 2, "%u of %u", &got, &count) == 2) total_seen += count;
}

// npbind.dat: big-endian tag/length records from 0x80; tag 0x10 is the NPWR id.
static std::string set_for(const std::string& title) {
    const std::string paths[] = {ROOT "/user/app/" + title + "/sce_sys/trophy2/npbind.dat",
                                 ROOT "/system_data/priv/appmeta/" + title + "/trophy2/npbind.dat",
                                 ROOT "/system_data/priv/appmeta/" + title + "/npbind.dat"};
    for (const std::string& p : paths) {
        std::string d = slurp(p);
        if (d.size() < 0x84 || be(d, 0, 4) != 0xd294a018) continue;
        for (size_t at = 0x80; at + 4 <= d.size();) {
            size_t tag = be(d, at, 2), len = be(d, at + 2, 2);
            if (at + 4 + len > d.size()) break;
            if (tag == 0x10) {
                std::string id = d.substr(at + 4, len).c_str();
                if (id.size() == 12 && !id.compare(0, 4, "NPWR") && id.find('/') == std::string::npos) return id;
                break;
            }
            at += 4 + len;
        }
    }
    return "";
}

// One record for the overlay: a ten-step bar, then only the grades that were earned.
static void format_record(char* out, size_t cap, const char* title, const Summary& s, unsigned total) {
    unsigned filled = s.earned * 10 / total;
    if (!filled && s.earned) filled = 1;
    if (filled > 10) filled = 10;
    std::string bar;
    for (unsigned i = 0; i < 10; ++i) bar += i < filled ? "■" : "□";
    const struct { const char* name; unsigned count; } grades[] = {
        {"Plat", s.plat}, {"Gold", s.gold}, {"Silver", s.silver}, {"Bronze", s.bronze}, {"Other", s.unknown}};
    std::string list;
    for (const auto& g : grades)
        if (g.count) list += (list.empty() ? "\n" : " · ") + std::string(g.name) + " " + std::to_string(g.count);
    std::snprintf(out, cap, "@%s\nTrophies  %s  %u/%u  ·  %u%%%s\n", title, bar.c_str(), s.earned, total,
                  s.earned * 100 / total, list.c_str());
}

static void one_title(const std::string& title, int& linked, int& written) {
    if (title.size() != 9) return;
    const std::string set = set_for(title);
    if (set.empty()) return;
    ++linked;
    Summary best;
    unsigned best_total = 0;
    if (DIR* users = opendir(ROOT "/user/home")) {
        while (dirent* u = readdir(users)) {
            if (u->d_name[0] == '.') continue;
            const std::string path = std::string(ROOT "/user/home/") + u->d_name + "/trophy2/nobackup/data/" + set + "/TRPTITLE.DAT";
            // Open the file instead of calling access(): access() checks the real uid, not the
            // effective one that the later read uses.
            FILE* probe = std::fopen(path.c_str(), "rb");
            if (!probe) {
                const int err = errno;
                ++no_data;
                if (err == ENOENT) ++absent;  // this user has no data for the set
                else std::snprintf(last_note, sizeof last_note, "errno %d %s", err, path.c_str());
                continue;
            }
            std::fclose(probe);
            Summary s;
            total_seen = 0;
            trophies(s, path, set, capture);
            if (!total_seen) ++unreadable;
            if (total_seen && (!best_total || s.earned > best.earned)) {
                best = s;
                best_total = total_seen;
            }
        }
        closedir(users);
    }
    if (!best_total) return;
    char text[200];
    format_record(text, sizeof text, title.c_str(), best, best_total);
    if (all.find("@" + title + "\n") == std::string::npos) {
        all += text;
        ++written;
    }
}

#ifdef __PROSPERO__
// Trophy folders refuse an ordinary payload (errno 13). Borrow system read access, then give it back.
struct Access {
    uint64_t auth;
    uint8_t caps[16];
    bool ok, applied = false;
    Access() {
        const pid_t pid = getpid();
        auth = kernel_get_ucred_authid(pid);
        ok = auth && !kernel_get_ucred_caps(pid, caps);
        if (!ok) return;
        uint8_t every[16];
        std::memset(every, 0xff, sizeof every);
        const bool id_set = !kernel_set_ucred_authid(pid, UINT64_C(0x4800000000010003));
        const bool caps_set = !kernel_set_ucred_caps(pid, every);
        applied = id_set && caps_set;
    }
    ~Access() {
        if (!ok) return;
        kernel_set_ucred_authid(getpid(), auth);
        kernel_set_ucred_caps(getpid(), caps);
    }
};
#endif

extern "C" int hltb_mytrophies_export(char* why, size_t cap) {
    int linked = 0, written = 0;
    no_data = absent = unreadable = save_fail = save_errno = 0;
    last_note[0] = 0;
    all.clear();
#ifdef __PROSPERO__
    Access access_guard;
    const int elevated = access_guard.applied;
#else
    const int elevated = 0;
#endif
    for (const char* root : {ROOT "/user/app", ROOT "/system_data/priv/appmeta"}) {
        if (DIR* d = opendir(root)) {
            int l = 0, w = 0;
            while (dirent* e = readdir(d)) one_title(e->d_name, l, w);
            closedir(d);
            if (l > linked) linked = l;
            if (w > written) written = w;
        }
    }
    const char* temp = OUT "hltb-my-trophy.tmp";
    FILE* f = std::fopen(temp, "w");
    bool ok = f && std::fwrite(all.data(), 1, all.size(), f) == all.size();
    if (f) ok = !std::fclose(f) && ok;
    if (!ok || std::rename(temp, OUT "hltb-my-trophy.txt")) { ++save_fail; save_errno = errno; }
    std::snprintf(why, cap, "linked=%d written=%d nodata=%d absent=%d unreadable=%d savefail=%d errno=%d "
                  "uid=%d ruid=%d elevated=%d note=%s",
                  linked, written, no_data, absent, unreadable, save_fail, save_errno,
                  (int)geteuid(), (int)getuid(), elevated, last_note);
    return written;
}
