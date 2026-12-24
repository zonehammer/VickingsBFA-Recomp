// Viking: Battle for Asgard's cheats: the game's own debug switches, still in the shipped game.
//
// Its debug menu (names from 82849480, 64 bytes each; on / off at 8288B180 + number * 24 + 4)
// has a SUPER_POWERS page: INVINCIBLE sets bit 4 of byte 1274 of the player's character,
// REFILL_POWER fills the rage, INFINITE_ARROWS is a switch the game reads, GIVE_MONEY adds
// gold. This does the same after the game's update (sub_8273E1A8), while each is on.
//
// One-hit kills had no code left behind its name. sub_8264DC40 is where a hit costs health:
// r3 = the health (+32 its character, +56 what is left), r4 = the damage, r6 = who hit.
// A character's +352 is only there for the player.
#include "game.h"

#if GAME_VBFA
#include "log.h"
#include "options.h"

#include "ppc_context.h"

#include <atomic>

extern "C" void __imp__sub_8273E1A8(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8264DC40(PPCContext& ctx, uint8_t* base);

namespace
{
    constexpr uint32_t kPlayer = 0x82A0A9CC;           // the player's character
    constexpr uint32_t kInfiniteArrows = 0x8288B180 + 74 * 24 + 4;
    constexpr uint32_t kFlags = 1274, kPlayerData = 352, kRage = 356;
    constexpr uint8_t kInvincible = 4;
    constexpr uint32_t kGold = 10000;

    bool Pointer(uint32_t p) { return p >= 0x40000000 && p < 0xC0000000 && !(p & 3); }

    void Once(std::atomic<bool>& said, const char* text)
    {
        if (!said.exchange(true))
            vbfa::Log("Cheats: %s", text);
    }
}

PPC_FUNC(sub_8273E1A8)
{
    __imp__sub_8273E1A8(ctx, base);
    using namespace vbfa::options;

    static bool s_arrows = false;
    if (const bool on = InfiniteAmmo(); on != s_arrows)
    {
        s_arrows = on;
        PPC_STORE_U8(kInfiniteArrows, on);
        vbfa::Log("Cheats: infinite throwing weapons %s", on ? "on" : "off");
    }

    const uint32_t player = PPC_LOAD_U32(kPlayer);
    if (!Pointer(player))
        return;
    static uint32_t s_invincible = 0;   // the character we made invincible
    if (GodMode())
    {
        static std::atomic<bool> said{ false };
        Once(said, "god mode");
        PPC_STORE_U8(player + kFlags, PPC_LOAD_U8(player + kFlags) | kInvincible);
        s_invincible = player;
    }
    else if (s_invincible)
    {
        if (s_invincible == player)
            PPC_STORE_U8(player + kFlags, PPC_LOAD_U8(player + kFlags) & ~kInvincible);
        s_invincible = 0;
    }
    if (const uint32_t rage = PPC_LOAD_U32(player + kRage); InfiniteGauge() && Pointer(rage))
    {
        const uint16_t most = PPC_LOAD_U16(rage + 28);
        if (int16_t(PPC_LOAD_U16(rage + 30)) < int16_t(most))
        {
            static std::atomic<bool> said{ false };
            Once(said, "rage filled");
            PPC_STORE_U16(rage + 30, most);
        }
    }
    if (const uint32_t data = PPC_LOAD_U32(player + kPlayerData); InfiniteGold() && Pointer(data))
    {
        const uint32_t purse = PPC_LOAD_U32(data + 836);
        if (Pointer(purse) && PPC_LOAD_U32(purse + 1028) < kGold)
        {
            static std::atomic<bool> said{ false };
            Once(said, "gold filled up");
            PPC_STORE_U32(purse + 1028, kGold);
        }
    }
}

PPC_FUNC(sub_8264DC40)
{
    const uint32_t victim = PPC_LOAD_U32(ctx.r3.u32 + 32), attacker = ctx.r6.u32;
    if (vbfa::options::OneHitKills() && Pointer(victim) && Pointer(attacker) && ctx.r4.s32 > 0 &&
        PPC_LOAD_U32(victim + kPlayerData) == 0 && PPC_LOAD_U32(attacker + kPlayerData) != 0)
    {
        const int32_t left = int16_t(PPC_LOAD_U16(ctx.r3.u32 + 56));
        static std::atomic<bool> said{ false };
        Once(said, "one-hit kill");
        if (ctx.r4.s32 < left)
            ctx.r4.s64 = left;
    }
    __imp__sub_8264DC40(ctx, base);
}
#endif
