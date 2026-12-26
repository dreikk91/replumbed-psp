#pragma once
/* What sim.elf (the game, 32-bit pointers) and solver.exe (the search) share. SimShared lies at the start of .sim_static:
 * sim_shared in the ELF. Pointers are 32-bit numbers on both sides. */
#include <stdint.h>

#define SIM_BASE 0x20000000u
#define SIM_BOOT_HEAP (48u << 20)
#define SIM_MAP_W 512
#define SIM_MAP_H 256
#define SIM_MAX_DOORS 64
#define SIM_MAX_VIEWS 32
#define SIM_MAX_OBJECTS 1024

enum { SIM_FRAME, SIM_LOG, SIM_STOPPED };                /* game to host */
enum { SIM_STEP, SIM_LAUNCH, SIM_READ_MAP };             /* host to game, the answer to SIM_FRAME */

/* The player and the stage at the start of a frame, before its keys are known. Positions are fx32 (1/4096 pixel), y goes up. */
struct SimObs {
    uint32_t frame;             /* the stage's input frame that comes next, -1 before it runs (psp_bot.cpp) */
    int32_t  x, y, vx, vy;
    int32_t  area;              /* Stage::loadedAreaID */
    uint32_t end_flags;         /* Stage::endFlags */
    uint32_t action, sub_action, physics, collision;
    uint16_t scene;
    uint8_t  switching;         /* the scene changes */
    uint8_t  has_player;
    int8_t   powerup, runtime_powerup;
    uint8_t  dead, defeated, transitioning, constrained;
    int16_t  damage_cooldown;
    uint8_t  beaten;            /* the world map has it as completed */
    uint8_t  busy;              /* Stage::busyFlags */
    uint8_t  pad[2];
    uint32_t events[2];         /* Stage::events: switches that are on */
    int32_t  time_left;
    int32_t  flagpole_x;
    uint32_t progress;          /* of what has to be fought or pumped up, in percent */
    int32_t  boss, boss_x, boss_y; /* its class id, 0: there is none now */
    uint32_t random;            /* Game::random's state, to compare two runs */
};

struct SimDoor {                /* an entrance of the area */
    uint16_t x, y;              /* pixels, y goes down */
    uint8_t  id, target_area, target_entrance, type;
    uint16_t flags;
    uint8_t  view, pad;
    int32_t  end_x, end_y;      /* of a connected pipe (flag 8): where the player comes out */
};

struct SimView {                /* a part of the area that the camera doesn't leave; pixels, y goes down */
    int32_t  x, y, w, h, id;
};

struct SimObject {              /* what the area's file has in it, or an actor that is there now (x, y then too) */
    uint16_t id;                /* class: an index in the process table */
    int16_t  events;            /* in a file: the two switches it works or waits for */
    int32_t  x, y;
    uint32_t settings;
};

struct SimShared {
    uint64_t game_rsp, host_rsp;
    uint32_t request, command, keys;
    uint32_t text;              /* SIM_LOG, SIM_STOPPED */
    uint32_t rom, rom_size;     /* the whole file, placed below 4 GB by the host */
    uint32_t boot_heap;         /* SIM_BOOT_HEAP bytes of zeros, also from the host */
    uint32_t group, stage, powerup, area; /* SIM_LAUNCH */
    uint8_t  undrawn[512];      /* by class id: not drawn in a draft */
    uint32_t draft;             /* models aren't looked at: faster, and hardly ever different */
    SimObs   obs;
    uint32_t area_count, door_count, view_count, object_count, actor_count;
    SimDoor  doors[SIM_MAX_DOORS];
    SimView  views[SIM_MAX_VIEWS];
    SimObject objects[SIM_MAX_OBJECTS], actors[SIM_MAX_OBJECTS];
    uint32_t tiles[SIM_MAP_W * SIM_MAP_H]; /* TileType */
};
