#pragma once
/* The game as a machine that can be stepped a frame at a time, and put back to any earlier frame. */
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include "sim.h"

[[noreturn]] inline void die(const std::string &why)
{
    fprintf(stderr, "solver: %s\n", why.c_str());
    exit(1);
}

inline std::vector<uint8_t> read_file(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) die("can't read " + path);
    return { std::istreambuf_iterator<char>(f), {} };
}

class Machine {
public:
    static constexpr uint32_t PAGE = 4096;
    static constexpr uint32_t NO_PAGE = ~0u;
    using Snapshot = std::vector<uint32_t>;     /* a page's number in the pool for each page of the state, then the game's rsp */

    SimShared *shared = nullptr;
    bool verbose = false, dead = false;         /* dead: it crashed or stopped; only restore() helps */
    uint64_t frames = 0;

    Machine(const std::string &elf_path, const std::string &rom_path)
    {
        self() = this;
        load(read_file(elf_path));
        std::vector<uint8_t> rom = read_file(rom_path);
        void *at = VirtualAlloc((void *)0x40000000ull, rom.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!at) die("no room for the ROM");
        memcpy(at, rom.data(), rom.size());
        shared->rom = (uint32_t)(uintptr_t)at;
        shared->rom_size = (uint32_t)rom.size();
        at = VirtualAlloc((void *)0x50000000ull, SIM_BOOT_HEAP, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!at) die("no room for the boot's tables");
        shared->boot_heap = (uint32_t)(uintptr_t)at;
        AddVectoredExceptionHandler(1, on_exception);
        refs.push_back(1);                      /* page 0 of the pool: zeros, what a page is until it is first written to */
        pool.push_back((uint8_t *)VirtualAlloc(nullptr, PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        current.assign(state_pages, 0);
        uint64_t *sp = (uint64_t *)(uintptr_t)(symbol("sim_stack") + 0x10000);
        *--sp = symbol("sim_entry");
        for (int i = 0; i < 6; i++) *--sp = 0;
        shared->game_rsp = (uint64_t)sp;
        enter();
        if (dead) die("the game doesn't start");
    }

    const SimObs &obs() const { return shared->obs; }

    /* One frame with these keys. */
    bool step(uint32_t keys)
    {
        shared->keys = keys;
        shared->command = SIM_STEP;
        frames++;
        enter();
        return !dead;
    }

    void launch(int group, int stage, int powerup, int area = 0)
    {
        shared->group = group;
        shared->stage = stage;
        shared->powerup = powerup;
        shared->area = area;
        shared->command = SIM_LAUNCH;
        enter();
    }

    /* Much faster: what makes no difference to the game isn't drawn. These are the classes that made none when they were tried
     * one by one; the player, piranha plants and some others do change something in the game when they are drawn. */
    void set_draft(bool on)
    {
        static const short undrawn[] = {
            3, 18, 19, 27, 28, 29, 31, 36, 41, 50, 51, 57, 58, 59, 60, 62, 63, 64, 66, 67, 71, 72, 77, 80, 82, 83,
            87, 89, 90, 91, 94, 95, 98, 106, 111, 112, 117, 118, 121, 127, 136, 147, 148, 149, 150, 151, 155, 156, 157,
            158, 159, 160, 161, 162, 165, 166, 167, 169, 170, 171, 172, 176, 177, 178, 188, 189, 193, 194, 195, 200,
            201, 202, 212, 227, 236, 237, 238, 240, 241, 244, 245, 246, 248, 249, 250, 252, 254, 257, 260, 262, 268,
            278, 279, 281, 287, 288, 289, 290, 291, 292, 293, 294, 295, 296, 297, 298, 301, 302, 303, 316, 325
        };
        shared->draft = on;
        for (short id : undrawn) shared->undrawn[id] = on;
    }

    void read_map() { shared->command = SIM_READ_MAP; enter(); }

    Snapshot save()
    {
        find_dirty();
        for (uint32_t i : dirty) {
            const uint8_t *now = page_at(i);
            if (memcmp(pool[current[i]], now, PAGE) == 0) continue;
            release(current[i]);
            current[i] = new_page(now);
        }
        watch_again();
        for (uint32_t p : current) refs[p]++;
        Snapshot s = current;
        s.push_back((uint32_t)shared->game_rsp);
        return s;
    }

    void restore(const Snapshot &s)
    {
        find_dirty();
        for (uint32_t i : dirty) { release(current[i]); current[i] = NO_PAGE; }
        dirty.clear();
        for (uint32_t i = 0; i < state_pages; i++) {
            if (current[i] == s[i]) continue;
            memcpy(page_at(i), pool[s[i]], PAGE);
            release(current[i]);
            refs[current[i] = s[i]]++;
            dirty.push_back(i);
        }
        watch_again();
        shared->game_rsp = s[state_pages];
        dead = false;
    }

    void drop(Snapshot &s)
    {
        if (s.empty()) return;
        for (uint32_t i = 0; i < state_pages; i++) release(s[i]);
        s.clear();
        s.shrink_to_fit();
    }

    size_t pages_in_use() const { return pool.size() - free_pages.size(); }
    uint32_t state_pages = 0;
    uint32_t symbol(const std::string &name) const
    {
        auto it = symbols.find(name);
        if (it == symbols.end()) die("no symbol " + name);
        return it->second;
    }

private:
    uint64_t state = 0, state_end = 0;
    std::map<std::string, uint32_t> symbols;
    std::vector<uint32_t> current, refs, free_pages;
    std::vector<uint8_t *> pool;
    std::vector<void *> written;
    std::vector<uint32_t> dirty;
    static constexpr uint8_t HOT = 20;
    std::vector<uint8_t> heat;
    uint32_t uses = 0;
    __attribute__((sysv_abi)) void (*game_switch)(uint64_t *, uint64_t) = nullptr;
    bool in_game = false;

    static Machine *&self() { static Machine *m; return m; }
    uint8_t *page_at(uint32_t i) const { return (uint8_t *)state + (uint64_t)i * PAGE; }

    void load(const std::vector<uint8_t> &elf)
    {
        auto u32 = [&](size_t at) { uint32_t v; memcpy(&v, &elf.at(at + 3) - 3, 4); return v; };
        auto u16 = [&](size_t at) { uint16_t v; memcpy(&v, &elf.at(at + 1) - 1, 2); return v; };
        if (elf.size() < 52 || memcmp(elf.data(), "\177ELF\1", 5) != 0) die("sim.elf is not a 32-bit ELF file");
        uint32_t sections = u32(0x20);
        for (int i = 0; i < u16(0x30); i++) {
            uint32_t s = sections + i * u16(0x2E);
            if (u32(s + 4) != 2) continue;      /* SHT_SYMTAB */
            uint32_t names = u32(sections + u32(s + 24) * u16(0x2E) + 16);
            for (uint32_t at = u32(s + 16), end = at + u32(s + 20); at < end; at += 16)
                symbols[(const char *)&elf[names + u32(at)]] = u32(at + 4);
        }
        size_t size = symbol("sim_end") - SIM_BASE;
        if (!VirtualAlloc((void *)(uintptr_t)SIM_BASE, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_EXECUTE_READWRITE))
            die("the game's memory is taken");
        for (int i = 0; i < u16(0x2C); i++) {
            uint32_t p = u32(0x1C) + i * u16(0x2A);
            if (u32(p) == 1) memcpy((void *)(uintptr_t)u32(p + 8), &elf[u32(p + 4)], u32(p + 16));
        }
        state = symbol("sim_state");
        state_end = symbol("sim_state_end");
        state_pages = (uint32_t)((state_end - state) / PAGE);
        written.resize(state_pages);
        heat.assign(state_pages, 0);
        shared = (SimShared *)(uintptr_t)symbol("sim_shared");
        game_switch = (decltype(game_switch))(uintptr_t)symbol("sim_switch");
    }

    void enter()
    {
        do {
            in_game = true;
            game_switch(&shared->host_rsp, shared->game_rsp);
            in_game = false;
            if (dead) return;
            if (shared->request == SIM_LOG && verbose) fputs((const char *)(uintptr_t)shared->text, stderr);
        } while (shared->request == SIM_LOG);
        if (shared->request == SIM_STOPPED) dead = true;
    }

    /* The game crashed: go on in the host as if the game had switched back. */
    static LONG CALLBACK on_exception(EXCEPTION_POINTERS *e)
    {
        Machine *m = self();
        if (!m->in_game || e->ExceptionRecord->ExceptionCode < 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
        if (m->verbose)
            fprintf(stderr, "crash %08lx at %08llx, address %08llx\n", e->ExceptionRecord->ExceptionCode, e->ContextRecord->Rip,
                    e->ExceptionRecord->NumberParameters > 1 ? (unsigned long long)e->ExceptionRecord->ExceptionInformation[1] : 0);
        m->dead = true;
        e->ContextRecord->Rsp = m->shared->host_rsp;
        e->ContextRecord->Rip = m->symbol("sim_resume");
        e->ContextRecord->EFlags &= ~0x400u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    /* The pages that were written to since they were last watched. The first write to a watched page is slow, so the ones that
     * are written to all the time aren't: they always count as dirty. */
    void find_dirty()
    {
        ULONG_PTR count = written.size();
        ULONG granularity;
        if (GetWriteWatch(0, (void *)state, state_pages * (size_t)PAGE, written.data(), &count, &granularity) != 0)
            die("GetWriteWatch failed");
        dirty.clear();
        for (size_t k = 0; k < count; k++) {
            dirty.push_back((uint32_t)(((uint64_t)written[k] - state) / PAGE));
            if (heat[dirty.back()] < HOT) heat[dirty.back()]++;
        }
    }

    void watch_again()
    {
        for (size_t k = 0, n; k < dirty.size(); k += n) {
            for (n = 1; k + n < dirty.size() && dirty[k + n] == dirty[k] + n && heat[dirty[k + n]] < HOT; n++) {}
            if (heat[dirty[k]] < HOT) ResetWriteWatch(page_at(dirty[k]), n * PAGE);
        }
        if (++uses % 10000 == 0) std::fill(heat.begin(), heat.end(), 0);       /* another place may have other hot pages */
    }

    uint32_t new_page(const uint8_t *from)
    {
        uint32_t p;
        if (free_pages.empty()) {
            constexpr int CHUNK = 256;
            uint8_t *chunk = (uint8_t *)VirtualAlloc(nullptr, CHUNK * PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!chunk) die("out of memory");
            for (int i = 0; i < CHUNK; i++) {
                free_pages.push_back((uint32_t)pool.size());
                pool.push_back(chunk + i * PAGE);
                refs.push_back(0);
            }
        }
        p = free_pages.back();
        free_pages.pop_back();
        memcpy(pool[p], from, PAGE);
        refs[p] = 1;
        return p;
    }

    void release(uint32_t p) { if (p && p != NO_PAGE && --refs[p] == 0) free_pages.push_back(p); }
};
