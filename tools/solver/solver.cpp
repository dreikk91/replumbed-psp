/* Finds the keys that beat a level without being hurt, by trying them in the game itself.
 *   solver.exe sim.elf rom solve <world>-<stage> [frames of a move] [stops]
 *                                    prints the level for bot_levels.txt; a stop to go to first: <area from 0>,<x>,<y>[,<event>]
 *   solver.exe sim.elf rom play <levels file>                                    plays them in a row, as the PSP does
 *   solver.exe sim.elf rom info <world>-<stage>
 */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <list>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include "machine.hpp"
#include "levels.hpp"
#include "route.hpp"
#include "search.hpp"

/* Plays the levels in a row, as the PSP does. */
static int verify(Machine &m, const std::vector<Level> &levels)
{
    int wrong = 0;
    m.set_draft(getenv("SOLVER_DRAFT") != NULL);      /* to see whether a draft is any different */
    for (const Level &l : levels) {
        if (!launch(m, l)) { printf("W%d-%d doesn't start\n", l.world, l.stage); return 1; }
        bool off = false;
        bool beaten = false;
        for (size_t f = 1; f < l.keys.size() + 300 && m.obs().frame != ~0u && !m.dead; f++) {
            if (f % CHECK_FRAMES == 0 && f / CHECK_FRAMES <= l.checks.size() && !off) {
                auto [x, y] = l.checks[f / CHECK_FRAMES - 1];
                if (m.obs().x != x || m.obs().y != y) {
                    off = true;
                    printf("W%d-%d is off course at frame %zu: %d,%d instead of %d,%d\n", l.world, l.stage, f, m.obs().x, m.obs().y, x, y);
                }
            }
            beaten |= m.obs().beaten;
            m.step(f < l.keys.size() ? l.keys[f] : 0);
        }
        wrong += off || !beaten;
        printf("W%d-%d %s, %zu frames\n", l.world, l.stage, beaten ? "beaten" : "LOST", l.keys.size());
        for (int i = 0; i < 4000 && !m.dead && m.obs().frame != ~0u; i++) m.step(0x10000);
    }
    return wrong;
}

static void info(Machine &m, Level l)
{
    auto title = m.save();
    Route route(m, l);
    std::vector<int> way;
    for (unsigned a = 0, n = 1; a < n; a++) {
        m.restore(title);
        if (!launch(m, l, a)) { printf("area %d doesn't start\n", a); continue; }
        m.read_map();
        if (a == 0) way = route.way(m.obs().x, m.obs().y);
        const SimObs &o = m.obs();
        const SimShared &s = *m.shared;
        n = s.area_count;
        printf("== W%d-%d area %d of %d id %d: at %d %d, time %d\n", l.world, l.stage, a, n, o.area, o.x >> 12, -o.y >> 12, o.time_left >> 12);
        for (unsigned i = 0; i < s.door_count; i++) { auto &d = s.doors[i]; printf("  door %d type %d at %d %d -> area %d door %d flags %x view %d, %.0f to go\n", d.id, d.type, d.x, d.y, d.target_area, d.target_entrance, d.flags, d.view, route.distance(0, o.area, (d.x + 8) << 12, -(d.y + 16) << 12)); }
        for (unsigned i = 0; i < s.view_count; i++) { auto &v = s.views[i]; printf("  view %d at %d %d size %d %d\n", v.id, v.x, v.y, v.w, v.h); }
        for (unsigned i = 0; i < s.object_count; i++) if (s.objects[i].id == 87 || s.objects[i].id == 263) printf("  warp %d at %d %d settings %x\n", s.objects[i].id, s.objects[i].x, s.objects[i].y, s.objects[i].settings);
        for (unsigned i = 0; i < s.object_count; i++) printf("  object %d at %d %d settings %x events %x\n", s.objects[i].id, s.objects[i].x, s.objects[i].y, s.objects[i].settings, (uint16_t)s.objects[i].events);
        printf("  goals:");
        for (unsigned i = 0; i < s.object_count; i++) for (int id : { 36, 43, 113, 119, 128, 129, 131, 132, 133, 135, 239, 265, 269 }) if (s.objects[i].id == id) printf(" %d at %d %d", id, s.objects[i].x, s.objects[i].y);
        printf(" (%d objects)\n", s.object_count);
            int right = 0, bottom = 0;
        for (unsigned i = 0; i < s.view_count; i++) { right = std::max(right, (s.views[i].x + s.views[i].w) / 16); bottom = std::max(bottom, (s.views[i].y + s.views[i].h) / 16); }
        for (int y = 0; y < std::min(bottom, SIM_MAP_H); y++) {
            printf("%4d ", y);
            for (int x = 0; x < std::min(right, SIM_MAP_W); x++) {
                if (std::find(way.begin(), way.end(), int(a * Route::CELLS + y * SIM_MAP_W + x)) != way.end()) { putchar('*'); continue; }
                uint32_t t = s.tiles[y * SIM_MAP_W + x];
                putchar(!t ? '.' : t & 0x10000000 ? '^' : t & 0x1000000 ? 'P' : t & 0x40000 ? '?' : t & 0x100000 ? 'B' : t & 0x200000 ? '/' : t & 0x400000 ? 'v' : t & 0x810000 ? '#'
                        : t & 0x8000000 ? '%' : t & 0x80000000 ? '=' : t & 0x4000000 ? 'H' : t & 0x2000000 ? '~' : t & 0x20000 ? 'o' : ',');
            }
            puts("");
        }
    }
}

int main(int argc, char **argv)
{
    if (argc < 5) die("what to do? (see solver.cpp)");
    Machine m(argv[1], argv[2]);
    std::string what = argv[3];
    if (what == "play") return verify(m, read_levels(argv[4]));
    Level l;
    l.powerup = 2;
    if (sscanf(argv[4], "%d-%d", &l.world, &l.stage) != 2) die("which level?");
    if (what == "info") { info(m, l); return 0; }
    std::vector<Route::Stop> stops;
    for (int i = 6; i < argc; i++) {
        Route::Stop s = {};
        if (sscanf(argv[i], "%d,%d,%d,%d", &s.area, &s.x, &s.y, &s.event) < 3) die("what stop?");
        stops.push_back(s);
    }
    Search search(m, l, argc > 5 ? atoi(argv[5]) : 10, stops);
    bool found = search.run();
    if (!l.keys.empty()) fputs(write_level(l).c_str(), stdout);
    return !found;
}
