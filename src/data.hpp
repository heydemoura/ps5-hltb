#pragma once
#include <string>
typedef void (*LogFn)(const char* fmt, ...);
struct Summary {
    long long seconds = 0;
    unsigned games = 0, earned = 0, plat = 0, gold = 0, silver = 0, bronze = 0, unknown = 0;
    std::string since;
    std::string top;  // JSON [name, time] pairs, five most played
    std::string sets;  // trophy progress rows  // first day in the system log, empty if not used
    std::string rows;  // HTML table rows, one per game
};
Summary read_console(LogFn log);
