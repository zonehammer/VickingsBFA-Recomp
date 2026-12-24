// Viking: Battle for Asgard: field of view.
//
// sub_82176750 builds the view, the projection and the culling planes of the camera at
// 82C00580 once per frame. +520 is its field of view, in degrees from top to bottom, and
// +664 the picture's height over its width (9/16). The angle is widened for that call and
// for sub_825E7888 (the corners of the view, f1 = the same angle) and then put back, so the
// game's own zooms, which start from the angle they find there, stay as they are.
#include "game.h"

#if GAME_VBFA
#include "log.h"
#include "options.h"

#include "ppc_context.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

extern "C" void __imp__sub_82176750(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_825E7888(PPCContext& ctx, uint8_t* base);

namespace
{
    constexpr uint32_t kFovY = 520;
    constexpr uint32_t kCameraManager = 0x82B3F430, kCurrentCamera = 3348;
    constexpr double kRad = 3.14159265358979 / 180.0;
    constexpr double kGameFovY = 55.0;   // the play cameras (CAM_PRESETS.TXT): 85.6 wide at 16:9

    float LoadFloat(uint8_t* base, uint32_t address)
    {
        uint32_t bits = PPC_LOAD_U32(address);
        float v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }
    void StoreFloat(uint8_t* base, uint32_t address, float v)
    {
        uint32_t bits;
        std::memcpy(&bits, &v, sizeof(bits));
        PPC_STORE_U32(address, bits);
    }

    // The angle to use for the game's `angle` (degrees, top to bottom).
    float Widen(float angle)
    {
        const int fov = vbfa::options::CameraFov();
        if (fov == vbfa::options::kGameCameraFov || !std::isfinite(angle) || angle < 2.0f || angle > 170.0f)
            return angle;
        const double wider = std::tan(fov * kRad / 2) * 9.0 / 16.0 / std::tan(kGameFovY * kRad / 2);
        return float(std::min(2 * std::atan(std::tan(angle * kRad / 2) * wider) / kRad, 110.0));
    }

    // The kind of camera in charge (its class), 0 before there is one.
    uint32_t CameraClass(uint8_t* base)
    {
        const uint32_t camera = PPC_LOAD_U32(kCameraManager + kCurrentCamera);
        return camera >= 0x82000000 || (camera >= 0x40000000 && camera < 0x80000000) ? PPC_LOAD_U32(camera) : 0;
    }
}

PPC_FUNC(sub_82176750)
{
    const uint32_t camera = ctx.r3.u32;
    const float angle = LoadFloat(base, camera + kFovY), wide = Widen(angle);

    // One line for each kind of camera and angle, to see which ones the player goes through.
    static uint64_t s_seen[32];
    static int s_count = 0;
    const uint64_t key = uint64_t(CameraClass(base)) << 32 | uint32_t(std::lround(angle));
    if (s_count < 32 && std::find(s_seen, s_seen + s_count, key) == s_seen + s_count)
    {
        s_seen[s_count++] = key;
        vbfa::Log("FOV: camera %08X, class %08X: %.2f degrees high, shown at %.2f (setting %d, the game's own is %d)",
                  camera, uint32_t(key >> 32), angle, wide, vbfa::options::CameraFov(), vbfa::options::kGameCameraFov);
    }

    // VBFA_CAMERA_LOG=1: where the camera is, every half second (compares frame rates).
    static const bool s_log = std::getenv("VBFA_CAMERA_LOG") != nullptr;
    if (s_log)
    {
        static float s_next = 0;
        const float time = LoadFloat(base, 0x8289A628);
        if (time >= s_next || time < s_next - 1)
        {
            s_next = time + 0.5f;
            vbfa::Log("Camera: game time %.2f, eye %.3f %.3f %.3f, looking at %.3f %.3f %.3f", time,
                      LoadFloat(base, camera + 336), LoadFloat(base, camera + 340), LoadFloat(base, camera + 344),
                      LoadFloat(base, camera + 352), LoadFloat(base, camera + 356), LoadFloat(base, camera + 360));
        }
    }

    if (wide != angle)
        StoreFloat(base, camera + kFovY, wide);
    __imp__sub_82176750(ctx, base);
    if (wide != angle)
        StoreFloat(base, camera + kFovY, angle);
}

PPC_FUNC(sub_825E7888)
{
    ctx.f1.f64 = double(Widen(float(ctx.f1.f64)));
    __imp__sub_825E7888(ctx, base);
}
#endif
