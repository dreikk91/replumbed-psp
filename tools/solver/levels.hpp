#pragma once
/* bot_levels.txt: three lines for each level, read by port/psp_bot.cpp too.
 *   <world>-<stage> <powerup>
 *   <keys in hex>*<frames> ...         the DS's keys from the first frame of the stage on
 *   <x>,<y> ...                        the player's position (fx32) before the keys of frames 60, 120, ... */
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

constexpr int CHECK_FRAMES = 60;

struct Level {
    int world = 0, stage = 0, powerup = 0;
    std::vector<uint16_t> keys;
    std::vector<std::pair<int, int>> checks;
};

inline std::vector<Level> read_levels(const std::string &path)
{
    std::vector<Level> levels;
    std::ifstream f(path);
    for (std::string name, keys, checks; std::getline(f, name) && std::getline(f, keys) && std::getline(f, checks);) {
        Level l;
        if (sscanf(name.c_str(), "%d-%d %d", &l.world, &l.stage, &l.powerup) != 3) break;
        std::istringstream k(keys), c(checks);
        for (std::string run; k >> run;) {
            unsigned value = 0, count = 0;
            sscanf(run.c_str(), "%x*%u", &value, &count);
            l.keys.insert(l.keys.end(), count, (uint16_t)value);
        }
        for (std::string at; c >> at;) {
            int x = 0, y = 0;
            sscanf(at.c_str(), "%d,%d", &x, &y);
            l.checks.push_back({ x, y });
        }
        levels.push_back(l);
    }
    return levels;
}

inline std::string write_level(const Level &l)
{
    std::ostringstream s;
    s << l.world << '-' << l.stage << ' ' << l.powerup << '\n';
    for (size_t i = 0, j; i < l.keys.size(); i = j) {
        for (j = i; j < l.keys.size() && l.keys[j] == l.keys[i]; j++) {}
        s << std::hex << std::uppercase << l.keys[i] << std::dec << '*' << j - i << ' ';
    }
    s << '\n';
    for (auto &c : l.checks) s << c.first << ',' << c.second << ' ';
    s << '\n';
    return s.str();
}
