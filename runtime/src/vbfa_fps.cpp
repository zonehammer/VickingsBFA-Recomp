// Viking: Battle for Asgard above 30 FPS, at the right game speed.
//
// The game moves by a fixed step per frame and has its own function to set the rate:
// sub_827E3CD8(f1 = rate) stores the rate (82849080, and as a number 82849084), the step
// (82A439A4 = 1 / rate) and the values made from it (82A439A8..B4: the step squared and
// three easing speeds). Everything reads those, so the rate only has to follow the frames.
//
// The picture is shown by sub_82197420, once per frame, in the menus and in the game. The
// rate for the next frame is set after it: the chosen one, or the real one while the PC
// can't keep up, so the game doesn't slow down with it. It never goes below 30, where the
// game slows down as it does on the console.
//
// One thing doesn't follow the step: the right stick. sub_82631208 gives how far the camera
// turns this frame (stick * step * speed), and the play camera then bends it: below 0.5 it
// becomes 0.5 * (2v)^3. A shorter frame gives a smaller number, which bends far more: at 120
// FPS a full stick turned at a quarter of the speed. So the bend is worked out for a 30 FPS
// frame, and this frame gets its share of that.
#include "game.h"

#if GAME_VBFA
#include "log.h"
#include "options.h"
#include "os.h"

#include "ppc_context.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

extern "C" void __imp__sub_82197420(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_827E3CD8(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_82631208(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8262E9F0(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8262EB48(PPCContext& ctx, uint8_t* base);

namespace
{
    constexpr uint32_t kRate = 0x82849080;       // 30.0
    constexpr uint32_t kGameTime = 0x8289A628;   // seconds the world has moved
    constexpr uint32_t kSlowMotion = 0x8289A634; // byte: the step is scaled
    constexpr double kLowestRate = 30.0;

    thread_local bool t_playCamera = false;   // in the play camera's turn (sub_8262E9F0) or tilt (sub_8262EB48)

    std::atomic<double> s_gameSeconds{ 0 }, s_realSeconds{ 0 };

    float LoadFloat(uint8_t* base, uint32_t address)
    {
        uint32_t bits = PPC_LOAD_U32(address);
        float v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }
}

namespace vbfa::options
{
    double GameSpeed()
    {
        double game = s_gameSeconds.exchange(0), real = s_realSeconds.exchange(0);
        return real > 0 ? game / real : 0;
    }
}

PPC_FUNC(sub_82197420)
{
    __imp__sub_82197420(ctx, base);

    // One thread shows the pictures at a time.
    static uint64_t last = 0;
    static float lastGameTime = 0;
    const uint64_t now = vbfa::os::MonotonicNs();
    const double frame = last ? double(now - last) / 1e9 : 0;
    last = now;

    const float gameTime = LoadFloat(base, kGameTime);
    const double moved = double(gameTime) - lastGameTime;
    lastGameTime = gameTime;
    // (Not across loading, a pause or slow motion.)
    if (frame > 0 && frame < 0.1 && moved > 0 && moved < 0.1 && !PPC_LOAD_U8(kSlowMotion))
    {
        s_gameSeconds = s_gameSeconds + moved;
        s_realSeconds = s_realSeconds + frame;
    }

    const double target = std::max(double(vbfa::options::Fps()), kLowestRate);
    double rate = target;
    if (frame > 1.25 / target)
        rate = std::max(1.0 / frame, kLowestRate);
    if (LoadFloat(base, kRate) != float(rate))
    {
        PPCContext call = ctx;
        call.fpscr.disableFlushMode();
        call.f1.f64 = double(float(rate));
        __imp__sub_827E3CD8(call, base);
        static double logged = 0;
        if (rate == target && logged != target)
        {
            logged = target;
            vbfa::Log("Game speed: the game's own step set to %.0f FPS (%.5f s a frame)", target, 1.0 / target);
        }
    }
}

PPC_FUNC(sub_8262E9F0)
{
    t_playCamera = true;
    __imp__sub_8262E9F0(ctx, base);
    t_playCamera = false;
}

PPC_FUNC(sub_8262EB48)
{
    t_playCamera = true;
    __imp__sub_8262EB48(ctx, base);
    t_playCamera = false;
}

// f1 = the stick, f2 = the step; returns the turn in f1.
PPC_FUNC(sub_82631208)
{
    const double step = ctx.f2.f64;
    __imp__sub_82631208(ctx, base);
    const double turn = ctx.f1.f64;
    if (!t_playCamera || turn == 0 || !(step > 0) || step > 0.0333)
        return;
    const double share = step * 30.0, full = turn / share;   // full: what a 30 FPS frame gets
    const double bent = (std::abs(full) < 0.5 ? 4 * full * full * full : full) * share;
    // The game bends what it is given: hand it the number that comes out as `bent`.
    ctx.f1.f64 = double(float(std::abs(bent) < 0.5 ? std::cbrt(bent / 4) : bent));
    static std::atomic<bool> logged{ false };
    if (!logged.exchange(true))
        vbfa::Log("Camera: the stick's response is worked out as at 30 FPS (step %.5f, %.3f a frame)", step, bent);
}
#endif
