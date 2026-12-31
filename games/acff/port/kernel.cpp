// Threads, semaphores, event flags, callbacks and memory, enough of the PSP's kernel for this game.
//
// Guest threads are contexts, not host threads. A generated unit always returns to the dispatcher before an
// import runs, so switching threads is a matter of swapping the registers inside the call that blocks.
#include "psp.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>

namespace circuit {
namespace {

// Below the load address, so no guest code lives here, and near enough to keep the dispatch table small.
constexpr u32 kReturn = 0x08800010u;      // $ra of a callback
constexpr u32 kThreadExit = 0x08800020u;  // $ra of a thread's entry function
constexpr u64 kVblankUs = 16683;
constexpr u32 kErrTimeout = 0x800201A8, kErrDeleted = 0x800201B5, kErrNoThread = 0x80020198,
              kErrNoSema = 0x80020199, kErrNoFlag = 0x8002019A, kErrSemaZero = 0x800201AD, kErrNoMemory = 0x80020190,
              kErrNoCallback = 0x800201A1;

enum class State { Dormant, Ready, Running, Waiting };

struct Thread {
    s32 uid = 0;
    std::string name;
    u32 entry = 0, stack = 0, stack_size = 0, exit_status = 0;
    s32 priority = 0;
    State state = State::Dormant;
    bool suspended = false;
    u32 wakeups = 0;
    u64 ready_order = 0;
    u64 wake_at = 0;  // 0 while waiting for something with no timeout
    std::function<void(Ctx &)> on_wake;
    Ctx ctx;
};
struct Waiter { s32 thread; u32 value, mode, out, timeout_ptr; };
struct Sema { std::string name; s32 count, max; std::vector<Waiter> waiters; };
struct Flag { std::string name; u32 bits; std::vector<Waiter> waiters; };
struct Callback { std::string name; u32 fn, common; s32 thread; bool pending; u32 count, argument; };
struct Block { u32 address, size; };
struct Event { u64 at; u64 order; std::function<void()> run; };

std::map<s32, Thread> g_threads;
std::map<s32, Sema> g_semas;
std::map<s32, Flag> g_flags;
std::map<s32, Callback> g_callbacks;
std::map<s32, Block> g_blocks;
std::vector<Event> g_events;
std::vector<s32> g_vblank_waiters;
s32 g_next_uid = 0x100, g_current = 0;
u64 g_now = 0, g_order = 0, g_vblanks = 0;
int g_nested = 0;
u32 g_heap_start = 0, g_heap_end = 0x0A000000;
std::map<std::string, s32> g_modules;

Thread *thread(s32 uid) {
    if (uid == 0) uid = g_current;
    const auto it = g_threads.find(uid);
    return it == g_threads.end() ? nullptr : &it->second;
}

std::string text(u32 address, std::size_t max = 32) {
    return address ? mem().read_c_string(address, max) : std::string();
}

void make_ready(Thread &t) {
    t.state = State::Ready;
    t.ready_order = ++g_order;
    t.wake_at = 0;
}

Thread *best_ready() {
    Thread *best = nullptr;
    for (auto &[uid, t] : g_threads) {
        if (t.state != State::Ready || t.suspended) continue;
        if (!best || t.priority < best->priority || (t.priority == best->priority && t.ready_order < best->ready_order))
            best = &t;
    }
    return best;
}

u64 next_event_time() {
    u64 at = ~0ull;
    for (const auto &e : g_events) at = std::min(at, e.at);
    for (const auto &[uid, t] : g_threads)
        if (t.state == State::Waiting && t.wake_at) at = std::min(at, t.wake_at);
    return at;
}

void run_due_events() {
    for (;;) {
        std::size_t next = g_events.size();
        for (std::size_t i = 0; i < g_events.size(); ++i)
            if (g_events[i].at <= g_now && (next == g_events.size() || g_events[i].at < g_events[next].at ||
                                            (g_events[i].at == g_events[next].at && g_events[i].order < g_events[next].order)))
                next = i;
        if (next == g_events.size()) break;
        auto run = std::move(g_events[next].run);
        g_events.erase(g_events.begin() + std::ptrdiff_t(next));
        run();
    }
    for (auto &[uid, t] : g_threads)
        if (t.state == State::Waiting && t.wake_at && t.wake_at <= g_now) make_ready(t);
}

void vblank() {
    ++g_vblanks;
    after(kVblankUs, vblank);
    for (const s32 uid : g_vblank_waiters) wake(uid);
    g_vblank_waiters.clear();
    host_vblank(g_vblanks);
    if (g_opt.max_vblanks && g_vblanks >= g_opt.max_vblanks) stop("reached --vblanks");
}

// Switches to the thread that should run now. `c` is the live register file.
void reschedule(Ctx &c) {
    if (g_nested) return;  // interrupt handlers and callbacks aren't preempted
    run_due_events();
    Thread *cur = thread(g_current);
    if (cur && cur->state == State::Running && !cur->suspended) {
        Thread *next = best_ready();
        if (!next || next->priority >= cur->priority) return;
        // A preempted thread keeps its place at the front of its queue.
        cur->state = State::Ready;
        cur->ready_order = 0;
    }
    if (cur) cur->ctx = c;
    Thread *next = best_ready();
    while (!next && !g_rt->stopped()) {
        const u64 at = next_event_time();
        if (at == ~0ull) { stop("every thread is waiting for something that can't happen"); return; }
        g_now = std::max(g_now, at);
        run_due_events();
        next = best_ready();
    }
    if (!next) return;
    next->state = State::Running;
    g_current = next->uid;
    c = next->ctx;
    psprecomp::set_runtime_thread_identity(next->uid, next->name);
    if (next->on_wake) std::exchange(next->on_wake, {})(c);
}

// Every import returns to its caller, but the wrapper only does that itself when the thread didn't change.
void leave(Ctx &c) { c.pc = c.gpr[31]; }

void exit_thread(Ctx &c, u32 status, bool remove) {
    Thread &t = *thread(g_current);
    t.state = State::Dormant;
    t.exit_status = status;
    if (remove) {
        g_blocks.erase(t.uid);
        g_threads.erase(t.uid);
        g_current = 0;
    }
    reschedule(c);
}

s32 allocate(s32 uid, u32 size, int type, u32 wanted) {
    size = (size + 255u) & ~255u;
    std::vector<Block> used;
    for (const auto &[id, b] : g_blocks) used.push_back(b);
    std::sort(used.begin(), used.end(), [](const Block &a, const Block &b) { return a.address < b.address; });
    used.push_back({g_heap_end, 0});
    u32 cursor = g_heap_start, found = 0;
    for (const auto &b : used) {
        if (b.address >= cursor + size) {
            if (type == 2) { if (wanted >= cursor && wanted + size <= b.address) found = wanted; }
            else if (type == 1 || type == 4) found = (b.address - size) & ~255u;  // from the top down
            else if (!found) found = cursor;
        }
        cursor = std::max(cursor, b.address + b.size);
    }
    if (!found) return 0;
    g_blocks[uid] = {found, size};
    return uid;
}

u32 free_memory(bool largest) {
    std::vector<Block> used;
    for (const auto &[id, b] : g_blocks) used.push_back(b);
    std::sort(used.begin(), used.end(), [](const Block &a, const Block &b) { return a.address < b.address; });
    used.push_back({g_heap_end, 0});
    u32 cursor = g_heap_start, total = 0, best = 0;
    for (const auto &b : used) {
        if (b.address > cursor) { total += b.address - cursor; best = std::max(best, b.address - cursor); }
        cursor = std::max(cursor, b.address + b.size);
    }
    return largest ? best : total;
}

bool flag_matches(u32 bits, u32 wanted, u32 mode) { return (mode & 1) ? (bits & wanted) != 0 : (bits & wanted) == wanted; }

void consume_flag(Flag &f, u32 wanted, u32 mode) {
    if (mode & 0x20) f.bits &= ~wanted;
    if (mode & 0x10) f.bits = 0;
}

// Runs the callbacks of the current thread that were notified. Only the ...CB calls get here.
bool run_callbacks(Ctx &c) {
    bool ran = false;
    for (auto &[uid, cb] : g_callbacks) {
        if (!cb.pending || cb.thread != g_current) continue;
        cb.pending = false;
        const u32 count = std::exchange(cb.count, 0u);
        call_guest(c, cb.fn, {count, cb.argument, cb.common});
        ran = true;
    }
    return ran;
}

// The game doesn't import WakeupThread, so a sleeping thread only ever wakes for its callbacks.
void sleep_forever(Ctx &c) {
    run_callbacks(c);
    ret(c, 0);
    block(c, g_now + 100000, sleep_forever);
}

// Exiting threads keep no list of who waits for them, so the waiter checks once a millisecond.
void wait_for_end(Ctx &c, s32 uid, u64 limit) {
    block(c, g_now + 1000, [uid, limit](Ctx &cc) {
        const Thread *other = thread(uid);
        if (!other) return ret(cc, kErrDeleted);
        if (other->state == State::Dormant) return ret(cc, other->exit_status);
        if (limit && g_now >= limit) return ret(cc, kErrTimeout);
        wait_for_end(cc, uid, limit);
    });
}

u64 timeout_at(u32 pointer) { return pointer ? g_now + std::max(1u, mem().load32(pointer)) : 0; }

void install_threads() {
    hle("ThreadManForUser", 0x446D8DE6, "sceKernelCreateThread", [](Ctx &c) {
        const s32 uid = g_next_uid++;
        const u32 size = std::max(0x1000u, (arg(c, 3) + 0xFFFu) & ~0xFFFu);
        if (!allocate(uid, size, 1, 0)) return ret(c, kErrNoMemory);
        Thread &t = g_threads[uid];
        t.uid = uid;
        t.name = text(arg(c, 0));
        t.entry = arg(c, 1);
        t.priority = s32(arg(c, 2));
        t.stack = g_blocks[uid].address;
        t.stack_size = size;
        ret(c, u32(uid));
    });
    hle("ThreadManForUser", 0xF475845D, "sceKernelStartThread", [](Ctx &c) {
        Thread *t = thread(s32(arg(c, 0)));
        if (!t || t->uid == g_current) return ret(c, kErrNoThread);
        if (t->state != State::Dormant) return ret(c, 0x800201A4);
        const u32 size = arg(c, 1), data = arg(c, 2);
        t->ctx = Ctx{};
        t->ctx.pc = t->entry;
        t->ctx.fcr31 = 0x00000E00;
        // The top of the stack holds the thread's own block, $k0 points at it.
        const u32 top = t->stack + t->stack_size - 0x100;
        mem().zero(top, 0x100);
        mem().store32(top + 0xC0, u32(t->uid));
        mem().store32(top + 0xC8, t->stack);
        u32 sp = top;
        if (size && data) {
            sp -= (size + 15u) & ~15u;
            std::vector<u8> bytes(size);
            mem().copy_out(data, bytes);
            mem().copy_in(sp, bytes);
            t->ctx.gpr[4] = size;
            t->ctx.gpr[5] = sp;
        }
        t->ctx.gpr[26] = top;
        t->ctx.gpr[28] = c.gpr[28];
        t->ctx.gpr[29] = sp - 64;
        t->ctx.gpr[30] = sp - 64;
        t->ctx.gpr[31] = kThreadExit;
        t->wakeups = 0;
        make_ready(*t);
        ret(c, 0);
        leave(c);
        reschedule(c);
    });
    hle("ThreadManForUser", 0xAA73C935, "sceKernelExitThread", [](Ctx &c) { exit_thread(c, arg(c, 0), false); });
    const auto remove = [](Ctx &c) {
        Thread *t = thread(s32(arg(c, 0)));
        if (!t) return ret(c, kErrNoThread);
        if (t->uid == g_current) return exit_thread(c, 0, true);
        const s32 uid = t->uid;
        for (auto &[id, s] : g_semas) std::erase_if(s.waiters, [&](const Waiter &w) { return w.thread == uid; });
        for (auto &[id, f] : g_flags) std::erase_if(f.waiters, [&](const Waiter &w) { return w.thread == uid; });
        g_blocks.erase(uid);
        g_threads.erase(uid);
        ret(c, 0);
    };
    hle("ThreadManForUser", 0x9FA03CD3, "sceKernelDeleteThread", remove);
    hle("ThreadManForUser", 0x383F7BCC, "sceKernelTerminateDeleteThread", remove);
    hle("ThreadManForUser", 0x9944F31F, "sceKernelSuspendThread", [](Ctx &c) {
        Thread *t = thread(s32(arg(c, 0)));
        if (!t) return ret(c, kErrNoThread);
        t->suspended = true;
        ret(c, 0);
    });
    hle("ThreadManForUser", 0x912354A7, "sceKernelRotateThreadReadyQueue", [](Ctx &c) {
        Thread &t = *thread(0);
        const s32 priority = arg(c, 0) ? s32(arg(c, 0)) : t.priority;
        ret(c, 0);
        if (priority != t.priority || g_nested) return;
        leave(c);
        t.ctx = c;
        make_ready(t);
        reschedule(c);
    });
    hle("ThreadManForUser", 0x293B45B8, "sceKernelGetThreadId", [](Ctx &c) { ret(c, u32(g_current)); });
    hle("ThreadManForUser", 0x94AA61EE, "sceKernelGetThreadCurrentPriority", [](Ctx &c) { ret(c, u32(thread(0)->priority)); });
    hle("ThreadManForUser", 0x82826F70, "sceKernelSleepThreadCB", [](Ctx &c) {
        ret(c, 0);
        Thread &t = *thread(0);
        if (t.wakeups) { --t.wakeups; return; }
        sleep_forever(c);
    });
    hle("ThreadManForUser", 0x278C0DF5, "sceKernelWaitThreadEnd", [](Ctx &c) {
        const s32 uid = s32(arg(c, 0));
        const u32 timeout = arg(c, 1);
        Thread *t = thread(uid);
        if (!t || uid == g_current) return ret(c, kErrNoThread);
        if (t->state == State::Dormant) return ret(c, t->exit_status);
        wait_for_end(c, uid, timeout_at(timeout));
    });
    hle("ThreadManForUser", 0xCEADEB47, "sceKernelDelayThread", [](Ctx &c) { ret(c, 0); block(c, g_now + std::max(1u, arg(c, 0))); });
    hle("ThreadManForUser", 0x68DA9E36, "sceKernelDelayThreadCB", [](Ctx &c) {
        const u32 us = arg(c, 0);
        run_callbacks(c);
        ret(c, 0);
        block(c, g_now + std::max(1u, us));
    });
    hle("ThreadManForUser", 0x82BC5777, "sceKernelGetSystemTimeWide", [](Ctx &c) { ret64(c, ++g_now); });

    hle("ThreadManForUser", 0xD6DA4BA1, "sceKernelCreateSema", [](Ctx &c) {
        g_semas[g_next_uid] = {text(arg(c, 0)), s32(arg(c, 2)), s32(arg(c, 3)), {}};
        ret(c, u32(g_next_uid++));
    });
    hle("ThreadManForUser", 0x28B6489C, "sceKernelDeleteSema", [](Ctx &c) {
        const auto it = g_semas.find(s32(arg(c, 0)));
        if (it == g_semas.end()) return ret(c, kErrNoSema);
        for (const auto &w : it->second.waiters)
            if (Thread *t = thread(w.thread)) { t->on_wake = [](Ctx &cc) { ret(cc, kErrDeleted); }; make_ready(*t); }
        g_semas.erase(it);
        ret(c, 0);
        leave(c);
        reschedule(c);
    });
    hle("ThreadManForUser", 0x3F53E640, "sceKernelSignalSema", [](Ctx &c) {
        const auto it = g_semas.find(s32(arg(c, 0)));
        if (it == g_semas.end()) return ret(c, kErrNoSema);
        Sema &s = it->second;
        s.count = std::min(s.max, s.count + s32(arg(c, 1)));
        while (!s.waiters.empty() && s.count >= s32(s.waiters.front().value)) {
            const Waiter w = s.waiters.front();
            s.waiters.erase(s.waiters.begin());
            s.count -= s32(w.value);
            if (Thread *t = thread(w.thread)) { t->on_wake = [](Ctx &cc) { ret(cc, 0); }; make_ready(*t); }
        }
        ret(c, 0);
        leave(c);
        reschedule(c);
    });
    hle("ThreadManForUser", 0x4E3A1105, "sceKernelWaitSema", [](Ctx &c) {
        const s32 uid = s32(arg(c, 0)), need = s32(arg(c, 1));
        const auto it = g_semas.find(uid);
        if (it == g_semas.end()) return ret(c, kErrNoSema);
        ret(c, 0);
        if (it->second.waiters.empty() && it->second.count >= need) { it->second.count -= need; return; }
        it->second.waiters.push_back({g_current, u32(need), 0, 0, 0});
        const s32 self = g_current;
        // Only a timeout runs this: a signal replaces it before waking the thread.
        block(c, timeout_at(arg(c, 2)), [uid, self](Ctx &cc) {
            if (const auto s = g_semas.find(uid); s != g_semas.end())
                std::erase_if(s->second.waiters, [&](const Waiter &w) { return w.thread == self; });
            ret(cc, kErrTimeout);
        });
    });
    hle("ThreadManForUser", 0x58B1F937, "sceKernelPollSema", [](Ctx &c) {
        const auto it = g_semas.find(s32(arg(c, 0)));
        if (it == g_semas.end()) return ret(c, kErrNoSema);
        if (it->second.count < s32(arg(c, 1))) return ret(c, kErrSemaZero);
        it->second.count -= s32(arg(c, 1));
        ret(c, 0);
    });

    hle("ThreadManForUser", 0x55C20A00, "sceKernelCreateEventFlag", [](Ctx &c) {
        g_flags[g_next_uid] = {text(arg(c, 0)), arg(c, 2), {}};
        ret(c, u32(g_next_uid++));
    });
    hle("ThreadManForUser", 0xEF9E4C70, "sceKernelDeleteEventFlag", [](Ctx &c) {
        const auto it = g_flags.find(s32(arg(c, 0)));
        if (it == g_flags.end()) return ret(c, kErrNoFlag);
        for (const auto &w : it->second.waiters)
            if (Thread *t = thread(w.thread)) { t->on_wake = [](Ctx &cc) { ret(cc, kErrDeleted); }; make_ready(*t); }
        g_flags.erase(it);
        ret(c, 0);
        leave(c);
        reschedule(c);
    });
    hle("ThreadManForUser", 0x1FB15A32, "sceKernelSetEventFlag", [](Ctx &c) {
        const auto it = g_flags.find(s32(arg(c, 0)));
        if (it == g_flags.end()) return ret(c, kErrNoFlag);
        Flag &f = it->second;
        f.bits |= arg(c, 1);
        for (std::size_t i = 0; i < f.waiters.size();) {
            const Waiter w = f.waiters[i];
            if (!flag_matches(f.bits, w.value, w.mode)) { ++i; continue; }
            f.waiters.erase(f.waiters.begin() + std::ptrdiff_t(i));
            if (w.out) mem().store32(w.out, f.bits);
            consume_flag(f, w.value, w.mode);
            if (Thread *t = thread(w.thread)) { t->on_wake = [](Ctx &cc) { ret(cc, 0); }; make_ready(*t); }
        }
        ret(c, 0);
        leave(c);
        reschedule(c);
    });
    hle("ThreadManForUser", 0x812346E4, "sceKernelClearEventFlag", [](Ctx &c) {
        const auto it = g_flags.find(s32(arg(c, 0)));
        if (it == g_flags.end()) return ret(c, kErrNoFlag);
        it->second.bits &= arg(c, 1);
        ret(c, 0);
    });
    hle("ThreadManForUser", 0x402FCF22, "sceKernelWaitEventFlag", [](Ctx &c) {
        const s32 uid = s32(arg(c, 0));
        const u32 wanted = arg(c, 1), mode = arg(c, 2), out = arg(c, 3);
        const auto it = g_flags.find(uid);
        if (it == g_flags.end()) return ret(c, kErrNoFlag);
        ret(c, 0);
        if (flag_matches(it->second.bits, wanted, mode)) {
            if (out) mem().store32(out, it->second.bits);
            consume_flag(it->second, wanted, mode);
            return;
        }
        it->second.waiters.push_back({g_current, wanted, mode, out, 0});
        const s32 self = g_current;
        block(c, timeout_at(arg(c, 4)), [uid, self, out](Ctx &cc) {
            if (const auto f = g_flags.find(uid); f != g_flags.end()) {
                std::erase_if(f->second.waiters, [&](const Waiter &w) { return w.thread == self; });
                if (out) mem().store32(out, f->second.bits);
            }
            ret(cc, kErrTimeout);
        });
    });

    hle("ThreadManForUser", 0xE81CAF8F, "sceKernelCreateCallback", [](Ctx &c) {
        g_callbacks[g_next_uid] = {text(arg(c, 0)), arg(c, 1), arg(c, 2), g_current, false, 0, 0};
        ret(c, u32(g_next_uid++));
    });
    hle("ThreadManForUser", 0xEDBA5844, "sceKernelDeleteCallback", [](Ctx &c) { ret(c, g_callbacks.erase(s32(arg(c, 0))) ? 0 : kErrNoCallback); });
    hle("ThreadManForUser", 0x349D6D6C, "sceKernelCheckCallback", [](Ctx &c) { const bool ran = run_callbacks(c); ret(c, ran); });
}

void install_memory() {
    hle("SysMemUserForUser", 0x237DBD4F, "sceKernelAllocPartitionMemory", [](Ctx &c) {
        const s32 uid = allocate(g_next_uid, arg(c, 3), int(arg(c, 2)), arg(c, 4));
        if (!uid) return ret(c, 0x800200D9);
        ++g_next_uid;
        ret(c, u32(uid));
    });
    hle("SysMemUserForUser", 0xB6D61D02, "sceKernelFreePartitionMemory", [](Ctx &c) { ret(c, g_blocks.erase(s32(arg(c, 0))) ? 0 : 0x800200CB); });
    hle("SysMemUserForUser", 0x9D9A5BA1, "sceKernelGetBlockHeadAddr", [](Ctx &c) {
        const auto it = g_blocks.find(s32(arg(c, 0)));
        ret(c, it == g_blocks.end() ? 0 : it->second.address);
    });
    hle("SysMemUserForUser", 0xA291F107, "sceKernelMaxFreeMemSize", [](Ctx &c) { ret(c, free_memory(true)); });
    hle("SysMemUserForUser", 0xF919F628, "sceKernelTotalFreeMemSize", [](Ctx &c) { ret(c, free_memory(false)); });

    const auto nothing = [](Ctx &c) { ret(c, 0); };
    for (const u32 nid : {0xBFA98062u, 0x79D1C3FAu, 0x3EE30821u}) hle("UtilsForUser", nid, "sceKernelDcache", nothing);
    hle("UtilsForUser", 0x37FB5C42, "sceKernelGetGPI", nothing);
    hle("UtilsForUser", 0x6AD345D7, "sceKernelSetGPO", nothing);
    hle("UtilsForUser", 0x91E4F6A7, "sceKernelLibcClock", [](Ctx &c) { ret(c, u32(++g_now)); });
    hle("UtilsForUser", 0x27CC57F0, "sceKernelLibcTime", [](Ctx &c) {
        const u32 t = u32(std::time(nullptr));
        if (arg(c, 0)) mem().store32(arg(c, 0), t);
        ret(c, t);
    });
    hle("UtilsForUser", 0x71EC4271, "sceKernelLibcGettimeofday", [](Ctx &c) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (arg(c, 0)) { mem().store32(arg(c, 0), u32(us / 1000000)); mem().store32(arg(c, 0) + 4, u32(us % 1000000)); }
        ret(c, 0);
    });
    hle("sceSuspendForUser", 0x090CCB3F, "sceKernelPowerTick", nothing);

    // The disc's own PRX files are the PSP's libraries. The host stands in for them, so loading one only needs an ID.
    hle("ModuleMgrForUser", 0xB7F46618, "sceKernelLoadModuleByID", [](Ctx &c) { ret(c, u32(g_next_uid++)); });
    hle("ModuleMgrForUser", 0x977DE386, "sceKernelLoadModule", [](Ctx &c) { ret(c, u32(g_next_uid++)); });
    hle("ModuleMgrForUser", 0x50F0C1EC, "sceKernelStartModule", [](Ctx &c) {
        if (arg(c, 3)) mem().store32(arg(c, 3), 0);
        ret(c, arg(c, 0));
    });
    hle("ModuleMgrForUser", 0xD1FF982A, "sceKernelStopModule", [](Ctx &c) {
        if (arg(c, 3)) mem().store32(arg(c, 3), 0);
        ret(c, 0);
    });
    hle("ModuleMgrForUser", 0x2E0911AA, "sceKernelUnloadModule", [](Ctx &c) { ret(c, arg(c, 0)); });
    hle("ModuleMgrForUser", 0xD675EBB8, "sceKernelSelfStopUnloadModule", [](Ctx &) { stop("the game quit"); });
    hle("LoadExecForUser", 0x05572A5F, "sceKernelExitGame", [](Ctx &) { stop("the game quit"); });
    hle("LoadExecForUser", 0x4AC57943, "sceKernelRegisterExitCallback", nothing);
    hle("StdioForUser", 0x172D316E, "sceKernelStdin", nothing);
    hle("StdioForUser", 0xA6BAB2E9, "sceKernelStdout", [](Ctx &c) { ret(c, 1); });
    hle("StdioForUser", 0xF78BA90A, "sceKernelStderr", [](Ctx &c) { ret(c, 2); });
}

// A busy loop never enters the kernel, so guest work has to move the clock on too.
void on_guest_work(psprecomp::Runtime &, Ctx &c) {
    static u32 calls = 0, pc = 0;
    static auto registers = c.gpr;
    // The movie player waits for its last pictures to be shown in a loop like that, and at the usual pace half a frame of
    // it took 15 seconds. The same registers again mean nothing changes until another thread runs, so skip to that.
    if (c.pc == pc && c.gpr == registers) g_now = std::max(g_now, next_event_time());
    if (++calls % 64 == 0) g_now += 20;
    // This can land on a different part of the loop each time, so what it's compared to has to stay for a while.
    if (calls % 16 == 0) { pc = c.pc; registers = c.gpr; }
    reschedule(c);
}

// Some threads poll in a loop that only ever makes system calls, so those have to take time as well.
void charge(Ctx &c, s32 caller) {
    if (g_nested || g_current != caller || g_rt->stopped()) return;
    if (++g_now < next_event_time()) return;
    leave(c);
    reschedule(c);
}

}  // namespace

void hle(const char *library, u32 nid, const char *name, Hle fn) {
    g_rt->nids().add(library, nid, name);
    g_rt->register_hle(library, nid, [name, fn = std::move(fn)](psprecomp::Runtime &, Ctx &c) {
        const s32 who = g_current;
        if (!g_opt.trace) { fn(c); return charge(c, who); }
        std::fprintf(stderr, "[%llu %s] %s(%08x, %08x, %08x, %08x)", (unsigned long long)g_now,
                     thread(who) ? thread(who)->name.c_str() : "?", name, arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3));
        fn(c);
        if (g_current == who) std::fprintf(stderr, " = %08x\n", c.gpr[2]);
        else std::fprintf(stderr, " -> %s\n", thread(g_current) ? thread(g_current)->name.c_str() : "?");
        charge(c, who);
    });
}

u64 now_us() { return g_now; }
s32 current_thread() { return g_current; }
bool in_guest_callback() { return g_nested != 0; }
void stop(const std::string &why) { g_rt->stop(why); }

void after(u64 us, std::function<void()> fn) { g_events.push_back({g_now + us, ++g_order, std::move(fn)}); }

void wake(s32 uid) {
    if (Thread *t = thread(uid); t && t->state == State::Waiting) make_ready(*t);
}

void block(Ctx &c, u64 until_us, std::function<void(Ctx &)> done) {
    // An interrupt handler can't wait, so it gets its answer straight away.
    if (g_nested) { if (done) done(c); return; }
    Thread &t = *thread(0);
    leave(c);
    t.state = State::Waiting;
    t.wake_at = until_us;
    t.on_wake = std::move(done);
    reschedule(c);
}

void wait_vblank(Ctx &c) {
    g_vblank_waiters.push_back(g_current);
    block(c, 0);
}

u32 call_guest(Ctx &c, u32 address, std::initializer_list<u32> args) {
    Ctx call = c;
    int i = 4;
    for (const u32 a : args) call.gpr[i++] = a;
    call.gpr[31] = kReturn;
    call.gpr[29] = (c.gpr[29] - 0x400u) & ~15u;
    call.pc = address;
    ++g_nested;
    while (call.pc != kReturn && !g_rt->stopped())
        if (!g_rt->invoke_isolated_aot(call.pc, call)) {
            char message[64];
            std::snprintf(message, sizeof message, "a callback jumped to %08x, no code there", call.pc);
            stop(message);
        }
    --g_nested;
    return call.gpr[2];
}

void notify_callback(s32 uid, u32 argument) {
    if (const auto it = g_callbacks.find(uid); it != g_callbacks.end()) {
        it->second.pending = true;
        ++it->second.count;
        it->second.argument = argument;
    }
}

u64 vblank_count() { return g_vblanks; }

void install_kernel() {
    install_threads();
    install_memory();
    g_rt->register_function(kThreadExit, [](psprecomp::Runtime &, Ctx &c) { exit_thread(c, c.gpr[2], false); }, "thread exit");
    psprecomp::set_runtime_starvation_hook(on_guest_work, 64);
    after(kVblankUs, vblank);
}

s32 start_module(u32 entry, u32 heap_start) {
    g_heap_start = (heap_start + 0xFFFu) & ~0xFFFu;
    const s32 uid = g_next_uid++;
    allocate(uid, 0x40000, 1, 0);
    Thread &t = g_threads[uid];
    t.uid = uid;
    t.name = "module_start";
    t.entry = entry;
    t.priority = 32;
    t.stack = g_blocks[uid].address;
    t.stack_size = 0x40000;
    t.state = State::Running;
    const char path[] = "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN";
    const u32 top = t.stack + t.stack_size - 0x100, sp = top - 64;
    mem().copy_in(sp, {reinterpret_cast<const u8 *>(path), sizeof path});
    Ctx &c = g_rt->cpu();
    c.gpr[4] = sizeof path;
    c.gpr[5] = sp;
    c.gpr[26] = top;
    c.gpr[29] = c.gpr[30] = sp - 64;
    c.gpr[31] = kThreadExit;
    c.fcr31 = 0x00000E00;
    g_current = uid;
    psprecomp::set_runtime_thread_identity(uid, t.name);
    return uid;
}

}  // namespace circuit
