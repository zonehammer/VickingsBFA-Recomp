// Viking: Battle for Asgard's job workers, without the busy-waiting.
//
// The game splits a frame into jobs. Its worker threads run sub_825CAD90, which on the
// console never rests: with no job in the queue it takes the queue's lock, looks, lets go and
// starts again. On a PC that kept a core busy for each worker, all the time.
//
// This is the same loop, but a worker with nothing to do looks for a few microseconds more
// and then sleeps until a job is put in the queue (sub_825CA250) or a new frame's jobs are
// released (sub_825CA650). A 2 ms limit covers anything else (the game closing).
//
// The job system at 82BF99B0: 4096.. the workers' queue (pointers, the last one is next),
// 6148 how many, 6160 which workers may run (a bit for each), 6176 stop, 6180 workers
// running, 6184 jobs running, 6188 released, 6192 the lock.
#include "game.h"

#if GAME_VBFA
#include "log.h"
#include "options.h"
#include "os.h"

#include "ppc_context.h"

#include <atomic>
#include <immintrin.h>

extern "C" void __imp__sub_825CAD90(PPCContext& ctx, uint8_t* base);   // a worker's loop
extern "C" void __imp__sub_825CA250(PPCContext& ctx, uint8_t* base);   // put a job in a queue
extern "C" void __imp__sub_825CA650(PPCContext& ctx, uint8_t* base);   // release a frame's jobs
extern "C" void __imp__sub_825CAAC8(PPCContext& ctx, uint8_t* base);   // run a job
extern "C" void __imp__sub_82174C48(PPCContext& ctx, uint8_t* base);   // take one part of a job
void __imp__RtlEnterCriticalSection(PPCContext& ctx, uint8_t* base);
void __imp__RtlLeaveCriticalSection(PPCContext& ctx, uint8_t* base);

namespace
{
    constexpr uint32_t kJobs = 0x82BF99B0;
    constexpr uint32_t kQueue = kJobs + 4096, kCount = kJobs + 6148, kWorkers = kJobs + 6160, kStop = kJobs + 6176,
                       kWorkersRunning = kJobs + 6180, kJobsRunning = kJobs + 6184, kReleased = kJobs + 6188,
                       kLock = kJobs + 6192;
    constexpr int kMaxWorkers = 8;

    struct Worker
    {
        std::atomic<bool> asleep{ false };
        std::atomic<vbfa::os::WakeEvent*> wake{ nullptr };
    };
    Worker s_workers[kMaxWorkers];

    void Add(uint8_t* base, uint32_t address, int32_t n)
    {
        auto* p = reinterpret_cast<uint32_t*>(base + address);
        uint32_t was = __atomic_load_n(p, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(p, &was, __builtin_bswap32(__builtin_bswap32(was) + uint32_t(n)), false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        {
        }
    }

    bool MayRun(uint8_t* base, uint32_t worker)
    {
        return PPC_LOAD_U32(kReleased) == 1 && (PPC_LOAD_U32(kWorkers) & (1u << (worker & 31)));
    }

    bool SomethingToDo(uint8_t* base, uint32_t worker)
    {
        return PPC_LOAD_U32(kStop) != 0 || (MayRun(base, worker) && int32_t(PPC_LOAD_U32(kCount)) > 0);
    }

    void WakeWorkers()
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (auto& w : s_workers)
            if (w.asleep.load() && w.asleep.exchange(false))
                vbfa::os::SignalWake(w.wake.load());
    }

    void WaitForJobs(uint8_t* base, uint32_t worker)
    {
        // Jobs follow each other closely inside a frame: look a little longer first.
        const uint64_t until = vbfa::os::MonotonicNs() + 30'000;
        do
        {
            for (int i = 0; i < 16; i++)
            {
                if (SomethingToDo(base, worker))
                    return;
                _mm_pause();
            }
        } while (vbfa::os::MonotonicNs() < until);

        Worker& me = s_workers[worker];
        me.asleep = true;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!SomethingToDo(base, worker))
            vbfa::os::WaitWake(me.wake.load(), 2000);
        me.asleep = false;
    }
}

PPC_FUNC(sub_825CA250)
{
    __imp__sub_825CA250(ctx, base);
    WakeWorkers();
}

PPC_FUNC(sub_825CA650)
{
    __imp__sub_825CA650(ctx, base);
    WakeWorkers();
}

PPC_FUNC(sub_825CAD90)
{
    const uint32_t worker = PPC_LOAD_U8(ctx.r13.u32 + 268);   // the console core it runs on
    if (worker >= kMaxWorkers || !vbfa::options::GpuWait())
        return __imp__sub_825CAD90(ctx, base);
    if (!s_workers[worker].wake.load())
        s_workers[worker].wake = vbfa::os::CreateWakeEvent();
    vbfa::Log("Jobs: worker %u sleeps while there is nothing to do, instead of spinning", worker);

    const uint32_t stack = ctx.r1.u32;
    PPC_STORE_U32(stack - 128, stack);
    ctx.r1.u64 = stack - 128;
    Add(base, kWorkersRunning, 1);
    while (PPC_LOAD_U32(kStop) == 0)
    {
        uint32_t job = 0, part = 0;
        if (SomethingToDo(base, worker))
        {
            ctx.r3.u64 = kLock;
            __imp__RtlEnterCriticalSection(ctx, base);
            const int32_t count = int32_t(PPC_LOAD_U32(kCount));
            if (count > 0)
            {
                job = PPC_LOAD_U32(kQueue + uint32_t(count - 1) * 4);
                ctx.r3.u64 = job;
                __imp__sub_82174C48(ctx, base);
                part = ctx.r3.u32;
                if (part == 0)   // the last part of it
                    PPC_STORE_U32(kCount, PPC_LOAD_U32(kCount) - 1);
            }
            ctx.r3.u64 = kLock;
            __imp__RtlLeaveCriticalSection(ctx, base);
        }
        if (!job)
        {
            WaitForJobs(base, worker);
            continue;
        }
        Add(base, kJobsRunning, 1);
        ctx.r3.u64 = job;
        ctx.r4.u64 = 1;
        ctx.r5.u64 = part;
        ctx.r6.u64 = 1;
        __imp__sub_825CAAC8(ctx, base);
        Add(base, kJobsRunning, -1);
    }
    Add(base, kWorkersRunning, -1);
    ctx.r1.u64 = stack;
}
#endif
