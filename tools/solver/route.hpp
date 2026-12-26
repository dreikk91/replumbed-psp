#pragma once
/* How far it is from each place of a stage to its goal, on foot or through the air, doors and pipes. The search is guided by it. */
#include <algorithm>
#include <cmath>
#include <queue>
#include "machine.hpp"
#include "levels.hpp"

/* Up to the first frame of a stage. */
inline bool launch(Machine &m, const Level &l, int area = 0)
{
    m.launch(l.world - 1, l.stage - 1, l.powerup, area);
    for (int i = 0; i < 4000 && !m.dead && m.obs().frame == ~0u; i++) m.step(0);
    return !m.dead && m.obs().frame != ~0u;
}

class Route {
public:
    static constexpr float FAR_AWAY = 1e9f;

    /* A place to go to first, in pixels, y down; with an event it is reached when that is on (a switch, counted from 1).
     * Below zero: it is on for a while only, and the next stop must be reached in that time. Two that
     * aren't events: MINI, it got a mini mushroom; HEAD, it hits something above this place with its head; NEAR_HEAD, or about there: a block that flies to and fro. */
    static constexpr int MINI = 65, HEAD = 66, NEAR_HEAD = 67;
    struct Stop { int area, x, y, event; };

    /* The machine must be at the title. */
    Route(Machine &m, const Level &l, const std::vector<Stop> &stops = {}) : stops(stops)
    {
        auto title = m.save();
        for (unsigned a = 0, n = 1; a < n && a < 4; a++) {
            m.restore(title);
            if (!launch(m, l, a)) die("an area doesn't start");
            m.read_map();
            n = m.shared->area_count;
            areas.push_back({ m.obs().area, *m.shared });
        }
        m.restore(title);
        m.drop(title);
        prepare();
        for (const Stop &s : stops) {
            if (s.area >= (int)areas.size()) die("no such area");
            spread({ int(s.area * CELLS + s.y / 16 * SIM_MAP_W + s.x / 16) });
        }
        spread(find_goals());
        rest.assign(stops.size() + 1, 0);
        for (size_t s = stops.size(); s--;)
            rest[s] = rest[s + 1] + way_left(s + 1, areas[stops[s].area].id, stops[s].x << 12, -(stops[s].y + 8) << 12);
    }

    const std::vector<Stop> stops;

    /* In pixels, from the feet of a player at x, y (fx32), by all the stops from the given one on. */
    float distance(size_t stop, int area, int x, int y) const { return way_left(stop, area, x, y) + rest[stop]; }

    static bool is_on(int event, const SimObs &o) { return event == MINI ? o.runtime_powerup == 4 : o.events[(abs(event) - 1) / 32] >> (abs(event) - 1) % 32 & 1; }

    bool too_late(size_t stop, const SimObs &o) const { return stop > 0 && stops[stop - 1].event < 0 && !is_on(stops[stop - 1].event, o); }

    bool reached(size_t stop, const SimObs &o, bool hit_head) const
    {
        const Stop &s = stops[stop];
        if (s.event >= HEAD) return hit_head && areas[s.area].id == o.area && std::hypot((o.x >> 12) - s.x, (-o.y >> 12) - 8 - s.y) < 64 && (s.event != HEAD || std::abs((o.x >> 12) - s.x) < 9);
        if (s.event) return is_on(s.event, o);
        return areas[s.area].id == o.area && std::hypot((o.x >> 12) - s.x, (-o.y >> 12) - 8 - s.y) < 32;
    }

private:
    float way_left(size_t stop, int area, int x, int y) const
    {
        const std::vector<float> &distances = fields[stop];
        float px = x / 4096.f, py = -y / 4096.f - 8, best = FAR_AWAY;
        int cx = (int)std::floor(px / 16), cy = (int)std::floor(py / 16);
        for (size_t a = 0; a < areas.size(); a++) {
            if (areas[a].id != area) continue;
            for (int r = 1; r <= 4 && best >= FAR_AWAY; r++)
                for (int j = std::max(cy - r, 0); j <= std::min(cy + r, SIM_MAP_H - 1); j++)
                    for (int i = std::max(cx - r, 0); i <= std::min(cx + r, SIM_MAP_W - 1); i++)
                        best = std::min(best, distances[a * CELLS + j * SIM_MAP_W + i] + std::hypot(i * 16 + 8 - px, j * 16 + 8 - py));
        }
        return best;
    }

public:
    /* Which of the keys up and down a door or pipe near these feet wants: 1, 2. */
    int door_keys(int area, int x, int y) const
    {
        int cx = std::clamp(x >> 16, 0, SIM_MAP_W - 1), cy = std::clamp((-y - 0x8000) >> 16, 0, SIM_MAP_H - 1);
        for (size_t a = 0; a < areas.size(); a++)
            if (areas[a].id == area) return keys[a * CELLS + cy * SIM_MAP_W + cx];
        return 0;
    }

    /* The cells on the way from the start to the goal, without the stops: area index * CELLS + y * SIM_MAP_W + x. */
    std::vector<int> way(int x, int y) const
    {
        std::vector<int> cells;
        for (int c = std::max(-y >> 16, 0) * SIM_MAP_W + (x >> 16) - SIM_MAP_W; c >= 0 && cells.size() < 5000; c = next[c]) cells.push_back(c);
        return cells;
    }
    static constexpr int CELLS = SIM_MAP_W * SIM_MAP_H;

private:
    struct Area { int id; SimShared map; };
    std::vector<Area> areas;
    std::vector<std::vector<float>> fields;     /* for each stop, then for the goal: the distance of each area's cells, in pixels */
    std::vector<float> rest;                    /* from each stop to the goal */
    std::vector<float> cost;
    std::vector<uint32_t> views;
    std::vector<int> next;              /* the cell after each one on the way to the goal */
    std::vector<uint8_t> keys;          /* door_keys */
    struct Goal { int cell; float distance; };
    std::vector<std::vector<Goal>> doors;       /* from a door's target to the cells in front of the door */

    static bool solid(uint32_t tile)
    {
        return (tile & (0x10000 | 0x800000 | 0x10000000)) && !(tile & (0x40000 | 0x100000 | 0x20000000 | 0x80000000)); /* TileType */
    }
    static bool block(uint32_t tile) { return tile & (0x40000 | 0x80000 | 0x100000); }

    static constexpr int MARGIN = 4;    /* tiles the player can be out of a view */
    static constexpr float SOLID = 100; /* not impossible: some walls can be opened */

    std::vector<int> find_goals() const
    {
        std::vector<int> goals;
        /* class ids: flagpole, bosses, the switch behind the last one, warp cannon */
        const int kinds[] = { 36, 43, 113, 119, 128, 129, 131, 132, 133, 135, 239, 265, 269 };
        for (size_t a = 0; a < areas.size(); a++)
            for (unsigned i = 0; i < areas[a].map.object_count; i++) {
                const SimObject &o = areas[a].map.objects[i];
                if (std::find(std::begin(kinds), std::end(kinds), o.id) == std::end(kinds)) continue;
                for (int up = 0; up < (o.id == 36 ? 8 : 4); up++)
                    if (int y = o.y / 16 - up; y >= 0 && y < SIM_MAP_H && o.x / 16 < SIM_MAP_W) goals.push_back(int(a * CELLS + y * SIM_MAP_W + o.x / 16));
            }
        return goals;
    }

    /* Which views a cell is in, as bits; what is just outside counts too. The player can't leave one but through a door. */
    uint32_t views_at(const SimShared &map, int x, int y, int margin = MARGIN) const
    {
        uint32_t bits = 0;
        for (unsigned i = 0; i < map.view_count; i++) {
            const SimView &v = map.views[i];
            if (x + margin >= v.x / 16 && x - margin < (v.x + v.w) / 16 && y + margin >= v.y / 16 && y - margin < (v.y + v.h) / 16) bits |= 1u << i;
        }
        return bits;
    }

    /* Where the player stands to go in, or has come out. */
    std::vector<int> cells_before(size_t area, const SimDoor &d) const
    {
        struct Rect { int x0, x1, y0, y1; } r = { -1, 1, -1, 0 };       /* in tiles; a door */
        switch (d.type) {
        case 3: r = { 0, 1, -2, -1 }; break;    /* a pipe that opens upwards */
        case 4: r = { 0, 1, 1, 4 }; break;      /* downwards */
        case 5: r = { -2, -1, 0, 1 }; break;    /* to the left */
        case 6: r = { 1, 2, 0, 1 }; break;      /* to the right */
        }
        std::vector<int> cells;
        for (int y = std::max(d.y / 16 + r.y0, 0); y <= std::min(d.y / 16 + r.y1, SIM_MAP_H - 1); y++)
            for (int x = std::max(d.x / 16 + r.x0, 0); x <= std::min(d.x / 16 + r.x1, SIM_MAP_W - 1); x++)
                if (int c = int(area * CELLS + y * SIM_MAP_W + x); cost[c] < SOLID) cells.push_back(c);
        return cells;
    }

    /* The cells of a box, for the warps that are objects. */
    std::vector<int> cells_in(size_t area, int x0, int y0, int w, int h) const
    {
        std::vector<int> cells;
        for (int y = std::max(y0, 0); y < std::min(y0 + h, SIM_MAP_H); y++)
            for (int x = std::max(x0, 0); x < std::min(x0 + w, SIM_MAP_W); x++)
                if (int c = int(area * CELLS + y * SIM_MAP_W + x); cost[c] < SOLID) cells.push_back(c);
        return cells;
    }

    void prepare()
    {
        size_t cells = areas.size() * CELLS;
        keys.assign(cells, 0);
        views.assign(cells, 0);
        cost.assign(cells, 0);
        doors.assign(cells, {});
        for (size_t a = 0; a < areas.size(); a++) {
            const SimShared &map = areas[a].map;
            for (int x = 0; x < SIM_MAP_W; x++)
                for (int y = SIM_MAP_H - 1, height = 100; y >= 0; y--) {
                    size_t c = a * CELLS + y * SIM_MAP_W + x;
                    uint32_t tile = map.tiles[y * SIM_MAP_W + x];
                    height = tile & 0x10000000 ? 100 : tile & 0x94B90000 ? 0 : height + 1;
                    views[c] = views_at(map, x, y);
                    cost[c] = solid(tile) ? SOLID : block(tile) ? 10 : height > 6 ? 2 : 1;
                    if (cost[c] < SOLID && !views_at(map, x, y, 0)) cost[c] += 10;      /* for an entrance or a jump, not to walk along */
                    if (y > 0 && cost[c] < 40 && solid(map.tiles[(y - 1) * SIM_MAP_W + x])) cost[c] = 40;   /* the player is two tiles high */
                }
        }
        for (size_t a = 0; a < areas.size(); a++) {
            const SimShared &map = areas[a].map;
            auto leads = [&](const std::vector<int> &cells, unsigned area, unsigned entrance, float detour = 64) {     /* area: from 1; 0 is the same one */
                size_t to = area ? area - 1 : a;
                if (to >= areas.size()) return;
                for (unsigned k = 0; k < areas[to].map.door_count; k++)
                    if (const SimDoor &t = areas[to].map.doors[k]; t.id == entrance)
                        for (int from : cells_before(to, t)) for (int cell : cells) doors[from].push_back({ cell, detour });
            };
            for (unsigned i = 0; i < map.door_count; i++) {
                SimDoor d = map.doors[i];
                uint32_t tile = map.tiles[std::min(d.y / 16, SIM_MAP_H - 1) * SIM_MAP_W + std::min(d.x / 16, SIM_MAP_W - 1)];
                if (d.flags & 0x80 || !(tile & 0x1000000)) continue;                    /* TILE_ENTRANCE: the tile tells what it is */
                static const uint8_t mouths[] = { 3, 3, 4, 4, 0, 0, 0, 0, 5, 5, 6, 6, 0, 0, 0, 0, 3, 0, 4, 0, 0, 0, 0, 0, 5, 0, 6 }; /* TILE_PIPE_TOP_LEFT and so on */
                float detour = tile & 0x10000 && tile & 0x10 ? 3000 : 64;               /* for Mini Mario only */
                if (tile & 0x10000) d.type = (tile & 0x1F) < sizeof(mouths) ? mouths[tile & 0x1F] : 0;
                else d.type = 2;
                if (d.type == 0) continue;
                std::vector<int> cells = cells_before(a, d);
                for (int c : cells) keys[c] |= d.type == 3 ? 2 : d.type == 2 || d.type == 4 ? 1 : 0;
                if (d.flags & 8) {
                    for (int from : cells_in(a, d.end_x / 16 - 2, d.end_y / 16 - 2, 5, 5)) for (int cell : cells) doors[from].push_back({ cell, detour });
                    continue;
                }
                leads(cells, d.target_area, d.target_entrance, detour);
            }
            for (unsigned i = 0; i < map.object_count; i++) {
                const SimObject &o = map.objects[i];
                if (o.id == 87)         /* WarpEntrance */
                    leads(cells_in(a, o.x / 16, o.y / 16, (o.settings >> 8 & 15) + 1, (o.settings >> 4 & 15) + 1), o.settings >> 20 & 15, o.settings & 15);
                if (o.id == 204)        /* BellowsPipe */
                    for (int c : cells_in(a, o.x / 16, o.y / 16 - 3, 2, 3)) keys[c] |= 2;
                if (o.id == 204)
                    leads(cells_in(a, o.x / 16, o.y / 16 - 3, 2, 3), o.settings >> 20 & 15, o.settings & 15, 500);  /* it takes a while to open */
                if (o.id == 202) {      /* PipeCannon: to all of the way it shoots along */
                    static const struct { float speed, x, y; int straight; } shots[] = {    /* its targets */
                        { 8.3f, .6f, .8f, 6 }, { 8.3f, -.6f, .8f, 6 }, { 7.1f, .2f, .98f, 8 }, { 7.1f, -.2f, .98f, 8 }, { 8, 0, 1, 48 }, { 10, .7f, .7f, 18 } };
                    auto &shot = shots[(o.settings & 15) < 6 ? o.settings & 15 : 4];
                    std::vector<int> cells = cells_in(a, o.x / 16, o.y / 16 - 5, 2, 2);
                    for (int c : cells) keys[c] |= 2;
                    float x = o.x + 16, y = o.y - 64, vx = shot.speed * shot.x, vy = shot.speed * shot.y;
                    for (int frame = 0; frame < 200; frame++, x += vx, y -= vy, vy -= frame > shot.straight ? .31f : 0) {
                        int i = (int)x / 16, j = (int)y / 16;
                        if (x < 0 || y < 0 || i >= SIM_MAP_W || j >= SIM_MAP_H || solid(map.tiles[j * SIM_MAP_W + i])) break;
                        for (int cell : cells) doors[a * CELLS + j * SIM_MAP_W + i].push_back({ cell, 300 });
                    }
                }
                if (o.id == 263)        /* HiddenDoor */
                    for (int c : cells_in(a, o.x / 16 - 1, o.y / 16 - 1, 3, 2)) keys[c] |= 1;
                if (o.id == 263)
                    leads(cells_in(a, o.x / 16, o.y / 16 - 1, 1, 2), o.settings >> 8 & 255, o.settings & 255, 800);     /* there after a switch only */
            }
        }
    }

    void spread(const std::vector<int> &goals)
    {
        std::vector<float> distances(areas.size() * CELLS, FAR_AWAY);
        next.assign(distances.size(), -1);
        using Item = std::pair<float, int>;
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
        for (int g : goals) { distances[g] = 0; open.push({ 0, g }); }
        while (!open.empty()) {
            auto [d, c] = open.top();
            open.pop();
            if (d > distances[c]) continue;
            auto reach = [&](size_t n, float step) {
                if (d + step < distances[n]) { distances[n] = d + step; next[n] = c; open.push({ d + step, (int)n }); }
            };
            for (const Goal &g : doors[c]) reach(g.cell, g.distance);
            int x = c % SIM_MAP_W, y = c % CELLS / SIM_MAP_W, first = c - c % CELLS;
            for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                if (x + dx < 0 || x + dx >= SIM_MAP_W || y + dy < 0 || y + dy >= SIM_MAP_H) continue;
                size_t n = first + (y + dy) * SIM_MAP_W + x + dx;
                if ((views[n] & views[c] || !views[c])
                    && (!dx || !dy || (cost[first + y * SIM_MAP_W + x + dx] < SOLID && cost[first + (y + dy) * SIM_MAP_W + x] < SOLID)))
                {
                    /* From n to c. Upwards takes a jump; some tiles are solid only for who comes from above, or from below. */
                    uint32_t tile = areas[c / CELLS].map.tiles[c % CELLS];
                    bool blocked = (dy < 0 && tile & 0x80000000 && !(tile & 0x200000)) || (dy > 0 && tile & 0x40000000);
                    reach(n, (dx && dy ? 22.6f : 16.f) * (blocked ? SOLID : cost[n] * (dy > 0 && !(tile & 0x4000000) ? 2 : 1)));
                }
            }
        }
        fields.push_back(distances);
    }
};
