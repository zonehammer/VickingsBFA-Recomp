// Viking: Battle for Asgard's sound, without the short drop-outs.
//
// The game plays everything through one XAudio voice (sub_821C34F0 makes it): 32 packets of
// 128 samples are queued. Once a frame of 256 samples the voice calls back (sub_821C34C8), and
// an event wakes a thread that queues the next two (sub_821C3978, twice). On the console the
// frames came one by one. A PC's sound card takes two or more at a time: their events could
// become one wake-up, two packets were queued for four, and after some seconds the queue was
// empty: 59 ms of silence, again and again.
//
// Here the frames are counted, and two packets are queued for each.
#include "game.h"

#if GAME_VBFA
#include "log.h"

#include "ppc_context.h"

#include <atomic>

extern "C" void __imp__sub_821C34C8(PPCContext& ctx, uint8_t* base);   // a frame was played
extern "C" void __imp__sub_821C3978(PPCContext& ctx, uint8_t* base);   // queue the next packet
extern "C" void __imp__sub_821C37B8(PPCContext& ctx, uint8_t* base);   // close the voice

namespace
{
    constexpr uint32_t kPacketNumber = 0x180040;   // the next packet's place in the ring

    struct Voice
    {
        std::atomic<uint32_t> object{ 0 };
        std::atomic<int32_t> owed{ 0 };   // packets played and not replaced yet
    };
    Voice s_voices[4];

    Voice* Find(uint32_t object, bool add)
    {
        for (auto& v : s_voices)
            if (v.object.load() == object)
                return &v;
        if (add)
            for (auto& v : s_voices)
                if (uint32_t none = 0; v.object.compare_exchange_strong(none, object))
                    return &v;
        return nullptr;
    }
}

PPC_FUNC(sub_821C34C8)
{
    if (Voice* v = Find(PPC_LOAD_U32(ctx.r3.u32), true))
        if (v->owed.load() < 32)   // all there is room for
            v->owed += 2;
    __imp__sub_821C34C8(ctx, base);
}

PPC_FUNC(sub_821C3978)
{
    const uint32_t object = ctx.r3.u32;
    Voice* v = Find(object, false);
    if (!v)
        return __imp__sub_821C3978(ctx, base);
    int sent = 0;
    while (v->owed.load() > 0)
    {
        const uint32_t before = PPC_LOAD_U32(object + kPacketNumber);
        ctx.r3.u64 = object;
        __imp__sub_821C3978(ctx, base);
        if (PPC_LOAD_U32(object + kPacketNumber) == before)
            break;   // stopped: nothing was queued
        v->owed--;
        sent++;
    }
    if (static std::atomic<int> said{ 0 }; sent > 2 && said++ == 0)
        vbfa::Log("Sound: %d packets queued for one wake-up (the game's own two would have been too few)", sent);
}

PPC_FUNC(sub_821C37B8)
{
    const uint32_t object = ctx.r3.u32;
    __imp__sub_821C37B8(ctx, base);
    if (Voice* v = Find(object, false))
    {
        v->owed = 0;
        v->object = 0;
    }
}
#endif
