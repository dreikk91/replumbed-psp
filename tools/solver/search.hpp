#pragma once
/* Best-first search over the player's moves. A move is a set of keys for some frames; every place it leads to is a real state of
 * the game, so whatever is found works. States in which the player was hurt are given up. */
#include <chrono>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include "route.hpp"

enum { KEY_A = 1, KEY_RIGHT = 0x10, KEY_LEFT = 0x20, KEY_UP = 0x40, KEY_DOWN = 0x80, KEY_Y = 0x800 };

class Search {
public:
    Search(Machine &m, Level &level, int move_frames, const std::vector<Route::Stop> &stops)
        : m(m), level(level), move_frames(move_frames), route(m, level, stops) {}

    bool run()
    {
        title = m.save();
        m.set_draft(true);
        if (!launch(m, level)) die("the level doesn't start");
        start = std::chrono::steady_clock::now();
        nodes.push_back({ -1, 1, 0, 0, 0, 0 });
        nodes[0].footing = way_left(0);
        store(0);
        for (auto &queue : open) queue.push({ 0, 0 });
        if (const char *from = getenv("SOLVER_FROM")) {     /* goes on from a way that SOLVER_WAY has printed */
            std::string way = from, token;
            for (size_t i = 0, e; i < way.size(); i = e + 1) {
                e = std::min(way.find(' ', i), way.size());
                int k, f;
                if (sscanf(way.substr(i, e - i).c_str(), "%x*%d", &k, &f) != 2) continue;
                Node n = { (int)nodes.size() - 1, 0, (uint16_t)k, (uint16_t)k, (uint16_t)f, 0 };
                for (int j = 0; j < f; j++) m.step(k);
                n.frame = m.obs().frame;
                if (f) add(n);
            }
            at = -1;
        }
        for (int turn = 0; !open[0].empty() || !open[1].empty() || !open[2].empty(); turn++) {
            auto &queue = open[turn % 3];
            while (!queue.empty() && nodes[queue.top().second].expanded) queue.pop();
            if (queue.empty()) continue;
            int n = queue.top().second;
            queue.pop();
            nodes[n].expanded = true;
            if (!go_to(n)) continue;
            if (!nodes[n].stored) store(n);
            std::vector<Move> moves = possible_moves(nodes[n]);
            for (size_t i = 0; i < moves.size(); i++) {
                if (i || n != at) m.restore(snapshots.find(n)->second.state);
                at = -1;
                if (attempt(n, moves[i])) return finish();
            }
            at = -1;
            if (++expanded % 500 == 0) report();
        }
        fprintf(stderr, "W%d-%d: nothing left to try\n", level.world, level.stage);
        return false;
    }

private:
    struct Move { uint16_t first, rest; int frames; };
    struct Node {
        int parent;
        int frame;              /* the stage's frame that comes next */
        uint16_t first, rest;   /* the keys that lead here: of the first frame, of the others */
        uint16_t frames, wait;  /* how many frames, and then without keys */
        int waited = 0;         /* all the frames without control so far: they don't count against a way */
        float footing = 0;      /* the way left from where the player last stood, climbed or swam */
        bool stored = false, expanded = false;
        uint8_t stops = 0;      /* how many of the route's stops it has been to */
    };
    struct Stored { Machine::Snapshot state; std::list<int>::iterator use; };

    Machine &m;
    Level &level;
    int move_frames;
    Route route;
    Machine::Snapshot title;
    std::vector<Node> nodes;
    std::unordered_map<int, Stored> snapshots;
    std::list<int> uses;        /* nodes with a snapshot, the last used first */
    /* By the frames so far + greed * the frames that are left at least. The greedy ones hurry on and wait where they are stuck,
     * the others see to it that a step back is tried too. They take turns. */
    struct Tuning { double greed, in_the_air, again, same, crowd; };    /* in_the_air: how much of the way made there counts; the others: per earlier visit */
    static constexpr Tuning TUNING[3] = { { 3, .2, 1, 10, 10 }, { 9, 0, 0, 10, 40 }, { 25, .1, 0, 20, 100 } };
    std::priority_queue<std::pair<double, int>, std::vector<std::pair<double, int>>, std::greater<>> open[3];
    std::unordered_set<uint64_t> seen;
    std::unordered_map<uint64_t, int> visits;
    std::chrono::steady_clock::time_point start;
    uint64_t expanded = 0;
    int at = -1;                /* the node the machine is at */
    double nearest = 1e18;
    uint32_t luck = 1;
    SimObs nearest_seen = {};
    int nearest_node = 0;
    bool hit_head = false;      /* the player, in the last move */

    static constexpr size_t MAX_PAGES = (1200u << 20) / Machine::PAGE;

    void store(int n)
    {
        while (m.pages_in_use() > MAX_PAGES && uses.size() > 2) {
            auto old = std::prev(uses.end());
            if (*old == 0) old = std::prev(old);    /* the start stays */
            drop(*old);
        }
        uses.push_front(n);
        snapshots.emplace(n, Stored{ m.save(), uses.begin() });
        nodes[n].stored = true;
        at = n;
    }

    void drop(int n)
    {
        auto it = snapshots.find(n);
        m.drop(it->second.state);
        uses.erase(it->second.use);
        snapshots.erase(it);
        nodes[n].stored = false;
    }

    void play(const Node &n)
    {
        for (int i = 0; i < n.frames; i++) m.step(i ? n.rest : n.first);
        for (int i = 0; i < n.wait; i++) m.step(0);
    }

    bool go_to(int n)
    {
        if (n == at) return true;
        std::vector<int> path;
        int from = n;
        for (; !nodes[from].stored; from = nodes[from].parent) path.push_back(from);
        Stored &s = snapshots.find(from)->second;
        uses.splice(uses.begin(), uses, s.use);
        m.restore(s.state);
        for (size_t i = path.size(); i--;) play(nodes[path[i]]);
        return !m.dead;
    }

    std::vector<Move> possible_moves(const Node &n)
    {
        const SimObs &o = m.obs();
        std::vector<Move> moves;
        bool ground = o.collision & 1, water = o.physics & 0x8000000, climbing = climbs(o);
        bool wall = o.action & 4;               /* PlayerBase.hpp: slides down a wall */
        bool new_jump = ground || water || wall || climbing;
        uint16_t was = n.wait ? 0 : n.rest;
        auto add = [&](uint16_t keys, bool jump, bool fire = false) {
            uint16_t first = keys, rest = keys;
            if (jump) { rest |= KEY_A; if (!(new_jump && was & KEY_A)) first |= KEY_A; }
            if (fire) first &= ~KEY_Y;
            moves.push_back({ first, rest, move_frames });
        };
        for (int side : { +KEY_RIGHT, +KEY_LEFT, 0 })
            for (bool jump : { false, true })
                if (!jump || new_jump || was & KEY_A) add(side | KEY_Y, jump);
        /* The others now and then only, unless they are likely to be of use. */
        int door = route.door_keys(o.area, o.x, o.y);
        auto lucky = [&] { return (luck = luck * 1103515245 + 12345) >> 16 & 1; };
        if (o.runtime_powerup == 2 && lucky()) add(KEY_RIGHT | KEY_Y, false, true);
        if (o.runtime_powerup == 2 && lucky()) add(KEY_LEFT | KEY_Y, false, true);
        if (door & 2 || lucky()) add(KEY_DOWN | KEY_Y, false);
        if (door & 1 || climbing || o.collision & 0x3C0) {
            add(KEY_UP | KEY_Y, false);
            if (new_jump || was & KEY_A) add(KEY_UP | KEY_Y, true);     /* into a pipe above */
        }
        if (lucky()) add(KEY_RIGHT, false);
        if (lucky()) add(KEY_LEFT, false);
        if (ground || climbing) moves.push_back({ 0, 0, 40 });                      /* something may move out of the way */
        return moves;
    }

    /* On a fence, a vine, a pole, or hanging from something (PlayerBase.hpp: PHYSICS_, ACTION_CLIMBING; SUB_ACTION_LOCK_HORIZONTAL and _GROUND_POUNDING at once; _SNOW_STUCK). */
    static bool climbs(const SimObs &o) { return o.physics & 0x8000 || o.action & 0x10000 || (o.sub_action & 0x20002) == 0x20002 || o.sub_action & 0x1000000; }

    /* Whether this move ends the level. */
    bool attempt(int parent, Move move)
    {
        Node n = { parent, 0, move.first, move.rest, 0, 0 };
        hit_head = false;
        for (; n.frames < move.frames; n.frames++) {
            int was = m.obs().physics;
            m.step(n.frames ? n.rest : n.first);
            hit_head |= (m.obs().physics & ~was & 0x800) != 0;      /* PHYSICS_HIT_CEILING */
            if (lost()) return false;
            if ((m.obs().end_flags & 1 && m.obs().boss != 93) || m.obs().beaten) { n.frames++; break; }
            if (waits()) { n.frames++; break; }
        }
        while (waits() || (m.obs().end_flags & 1 && m.obs().boss != 93)) {
            if (n.wait > 1500 || m.obs().frame == ~0u || m.obs().beaten) break;
            m.step(0);
            n.wait++;
            if (lost()) return false;
        }
        n.frame = m.obs().frame;
        if (m.obs().beaten) {
            nodes.push_back(n);
            return true;
        }
        if (n.frame < 0 || n.wait > 1500) return false;
        add(n);
        return false;
    }

    /* The keys do nothing: on the way to another area, in a cannon, sliding in (PlayerBase.hpp: SUB_ACTION_IN_PIPE_CANNON, _USING_, PHYSICS_ENTRANCE_OUT). */
    bool waits() const { const SimObs &o = m.obs(); return o.transitioning || o.switching || !o.has_player || o.sub_action & 0x280000 || o.physics & 1; }
    bool lost() const
    {
        const SimObs &o = m.obs();
        return m.dead || o.dead || o.defeated || (!waits() && o.runtime_powerup < level.powerup) || (o.frame != ~0u && o.scene != 3 && !o.switching && !o.beaten);
    }

    /* In frames, at a run. */
    double way_left(int stops) const
    {
        const SimObs &o = m.obs();
        double way = route.distance(stops, o.area, o.x, o.boss == 215 ? o.boss_y : o.y);
        if (o.boss == 215) way += 1800;
        else if (o.boss == 204) way += o.progress < 100 ? std::hypot(o.x - o.boss_x, o.y - o.boss_y) / 4096 : 0;    /* to the bellows of a BellowsPipe */
        else if (stops == (int)route.stops.size() && o.boss > 0) way = std::min(way, std::max(std::hypot(o.x - o.boss_x, o.y - o.boss_y) / 4096 - (o.boss == 93 ? 0 : 64), 0.));
        return way / 3 - (o.boss == 204 ? 1.5 : 6.) * std::min(o.progress, 100u);
    }

    static uint64_t mix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; return h ^ h >> 29; }

    void add(Node &n)
    {
        const SimObs &o = m.obs();
        uint64_t exact = n.frame;
        for (uint64_t v : { (uint64_t)o.x, (uint64_t)o.y, (uint64_t)o.vx, (uint64_t)o.vy, (uint64_t)o.action, (uint64_t)o.physics, (uint64_t)o.random, (uint64_t)o.sub_action, (uint64_t)(n.rest & KEY_A) })
            exact = mix(exact, v);
        if (!seen.insert(exact).second) return;
        for (n.stops = nodes[n.parent].stops; n.stops < route.stops.size() && route.reached(n.stops, o, hit_head); n.stops++)
            if (route.stops[n.stops].event >= Route::HEAD) hit_head = false;
        if (route.too_late(n.stops, o)) return;
        uint64_t place = o.area;
        for (uint64_t v : { (uint64_t)(o.x >> 16), (uint64_t)(o.y >> 16), (uint64_t)((o.vx + 0x800) >> 12), (uint64_t)(o.collision & 1 ? 0 : o.vy > 0 ? 1 : 2), (uint64_t)o.events[0], (uint64_t)o.events[1], (uint64_t)o.progress, (uint64_t)n.stops })
            place = mix(place, v);
        int again = visits[place]++, same = visits[mix(place, 1 + (n.frame - n.waited) / 50)]++;    /* the same place at about the same time */
        uint64_t moment = mix(mix(mix(mix(o.area, 2 + (o.x >> 17)), o.y >> 17), (n.frame - n.waited) / 20), n.stops);
        int crowd = visits[moment]++;
        double h = way_left(n.stops);
        if (h < nearest) { nearest = h; nearest_seen = o; nearest_node = (int)nodes.size(); }
        /* Way made in the air counts little until the player has come down on something: it could be the way into a pit. */
        bool footing = o.collision & 1 || o.physics & 0x8000000 || climbs(o) || n.wait || o.boss > 0;
        n.footing = footing ? h : nodes[n.parent].footing;
        double credit = footing ? 0 : h - n.footing;
        h -= credit;
        n.waited = nodes[n.parent].waited + n.wait;
        nodes.push_back(n);
        for (int i = 0; i < 3; i++) {
            const Tuning &t = TUNING[i];
            /* A boss lets itself be hurt now and then only: the greediest one tries to live to see that. */
            double time = i == 2 && o.boss > 0 && o.boss != 204 ? 0 : n.frame - n.waited;
            open[i].push({ time + t.greed * (h + credit * t.in_the_air) + t.again * again + t.same * same + t.crowd * crowd, (int)nodes.size() - 1 });
        }
    }

    void report()
    {
        double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const SimObs &o = m.obs(), &b = nearest_seen;
        fprintf(stderr, "W%d-%d %4.0f s: %llu expanded, %zu known, nearest %.0f: area %d at %d %d frame %d, now area %d at %d %d frame %d\n", level.world, level.stage, seconds,
                (unsigned long long)expanded, nodes.size(), nearest, b.area, b.x >> 12, -b.y >> 12, b.frame, o.area, o.x >> 12, -o.y >> 12, o.frame);
        if (expanded % 5000 == 0 && getenv("SOLVER_WAY")) {     /* the keys that lead to the nearest place, to see why it goes on no more */
            std::vector<int> path;
            for (int n = nearest_node; n > 0; n = nodes[n].parent) path.push_back(n);
            for (size_t i = path.size(); i--;) {
                const Node &n = nodes[path[i]];
                fprintf(stderr, "%x*1 %x*%d 0*%d ", n.first, n.rest, n.frames - 1, n.wait);
            }
            fprintf(stderr, "\n");
        }
    }

    /* The keys of the whole way, played once more from the title. */
    bool finish()
    {
        report();
        std::vector<int> path;
        for (int n = (int)nodes.size() - 1; n >= 0; n = nodes[n].parent) path.push_back(n);
        level.keys.assign(1, 0);
        for (size_t i = path.size(); i--;) {
            const Node &n = nodes[path[i]];
            for (int k = 0; k < n.frames; k++) level.keys.push_back(k ? n.rest : n.first);
            level.keys.insert(level.keys.end(), n.wait, 0);
        }
        m.restore(title);
        m.set_draft(false);
        if (!launch(m, level)) return false;
        bool beaten = false;
        for (size_t f = 1; f < level.keys.size() && !m.dead; f++) {
            if (f % CHECK_FRAMES == 0) level.checks.push_back({ m.obs().x, m.obs().y });
            m.step(level.keys[f]);
            beaten |= m.obs().beaten;
        }
        if (!beaten) fprintf(stderr, "W%d-%d: the way that was found doesn't work a second time\n", level.world, level.stage);
        return beaten;
    }
};
