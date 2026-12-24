// Hosts Xenia's GPU emulation (Vulkan backend) inside the runtime.
//
// Xenia's command processor, shader translator, texture / render-target caches
// and presenter are used unchanged. This file provides the few emulator
// services they expect (see runtime/xenia_shim): guest memory, host threads
// that can run the title's interrupt callback, and the "processor" that runs it.
//
// The renderer reads and writes physical memory through its own mapping, which is
// never protected. Pages it caches are write-watched in the title's views: the
// first CPU write invalidates the GPU copy (Xenia's scheme, see xe::Memory).
#include "vbfa_version.h"
#include "gpu/renderer.h"
#include "game.h"
#include "options.h"
#include "os.h"
#include "input.h"
#include "achievements.h"
#include "keybinds.h"
#include "gpu_info.h"
#include "photo.h"
#include "textentry.h"
#include "music.h"
#include <map>
#include <ctime>
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <functional>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <psapi.h>
#endif

#include "xenia/base/cvar.h"
#include "xenia/gpu/render_target_cache.h"
#include "third_party/cpptoml/include/cpptoml.h"
#include <sstream>
#include "xenia/base/logging.h"
#include "xenia/base/system.h"
#include "xenia/cpu/processor.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/vulkan/vulkan_graphics_system.h"
#if VBFA_HAVE_D3D12
#include "xenia/gpu/d3d12/d3d12_graphics_system.h"
#include "xenia/gpu/d3d12/pipeline_cache.h"
#include "xenia/gpu/d3d12/vbfa_colour.h"
#include "xenia/gpu/d3d12/vbfa_readback.h"
#endif
#include "xenia/kernel/kernel_state.h"
#include "xenia/memory.h"
#include "xenia/ui/presenter.h"
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#include "xenia/ui/window.h"
#include "xenia/ui/window_listener.h"
#include "xenia/ui/windowed_app_context_win.h"
#include "xenia/ui/window_win.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/immediate_drawer.h"
#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_internal.h"
#endif

DECLARE_bool(log_to_stdout);
DECLARE_bool(host_present_from_non_ui_thread);
DECLARE_int32(log_level);
DECLARE_bool(gpu_allow_invalid_fetch_constants);
DECLARE_int32(draw_resolution_scale_x);
DECLARE_int32(draw_resolution_scale_y);
#if VBFA_HAVE_D3D12
DECLARE_bool(d3d12_allow_variable_refresh_rate_and_tearing);
DECLARE_string(render_target_path_d3d12);
#endif
DECLARE_bool(vulkan_allow_present_mode_immediate);
DECLARE_uint32(texture_cache_memory_limit_soft);
DECLARE_uint32(texture_cache_memory_limit_hard);
DECLARE_uint32(texture_cache_memory_limit_render_to_texture);
DECLARE_path(dump_shaders);
DECLARE_path(log_file);

// ---------------------------------------------------------------------------
// Shim implementations
// ---------------------------------------------------------------------------
namespace
{
    struct Watch
    {
        xe::Memory::PhysicalMemoryInvalidationCallback callback;
        void* context;
    };
    std::mutex s_watchLock;
    std::vector<std::unique_ptr<Watch>> s_watches;

    thread_local xe::kernel::XThread* t_xthread = nullptr;

    void OnPhysicalWrite(uint32_t physStart, uint32_t length)
    {
        // Like Xenia's PhysicalHeap::TriggerCallbacks: the callbacks may invalidate
        // a wider range than the written page (up to 256 KB around it); unwatching
        // what all of them invalidated saves a fault per neighbouring page.
        // All under s_watchLock, which EnablePhysicalMemoryAccessCallbacks takes
        // too: otherwise the GPU thread could upload a neighbouring page again and
        // watch it between the callbacks and the unwatch below, which then removed
        // that new watch. The GPU kept that page as valid with nothing watching
        // it, so the game's later writes never reached the GPU (NeverDead: models
        // drawn from stale data after pausing until a restart, mostly on Proton).
        std::lock_guard lock(s_watchLock);
        if (s_watches.empty())
            return;
        uint64_t first = 0, last = UINT32_MAX;
        for (auto& w : s_watches)
        {
            auto r = w->callback(w->context, physStart, length, false);
            first = std::max<uint64_t>(first, r.first);
            last = std::min<uint64_t>(last, uint64_t(r.first) + std::max<uint32_t>(r.second, 1) - 1);
        }
        uint64_t reqLast = uint64_t(physStart) + length - 1;
        first = std::min<uint64_t>(first, physStart);
        last = std::max<uint64_t>(last, reqLast);
        constexpr uint64_t kMaxExcess = 4 * 1024 * 1024;
        first = std::max<uint64_t>(first, physStart & ~(kMaxExcess - 1));
        last = std::min<uint64_t>(last, reqLast | (kMaxExcess - 1));
        if (first < physStart || last > reqLast)
            vbfa::renderer_host::UnwatchPhysical(uint32_t(first), uint32_t(last - first + 1));
    }
}

#if GAME_DS
namespace vbfa::gamesettings
{
    int SwitchCount();
    const char* SwitchLabel(int i);
    const char* SwitchHelp(int i);
    bool SwitchOn(int i);
    void SetSwitch(int i, bool on);
    bool SwitchesNeedRestart();
}
#endif

namespace xe
{
    void* Memory::RegisterPhysicalMemoryInvalidationCallback(PhysicalMemoryInvalidationCallback callback,
                                                             void* callback_context)
    {
        std::lock_guard lock(s_watchLock);
        s_watches.push_back(std::make_unique<Watch>(Watch{ callback, callback_context }));
        return s_watches.back().get();
    }

    void Memory::UnregisterPhysicalMemoryInvalidationCallback(void* callback_handle)
    {
        std::lock_guard lock(s_watchLock);
        for (auto it = s_watches.begin(); it != s_watches.end(); ++it)
            if (it->get() == callback_handle)
            {
                s_watches.erase(it);
                return;
            }
    }

    void Memory::EnablePhysicalMemoryAccessCallbacks(uint32_t physical_address, uint32_t length,
                                                     bool enable_invalidation_notifications, bool)
    {
        if (enable_invalidation_notifications)
        {
            std::lock_guard lock(s_watchLock);   // see OnPhysicalWrite
            vbfa::renderer_host::WatchPhysical(physical_address, length);
        }
    }

    // No native message boxes: log and carry on (FatalError aborts afterwards).
    void ShowSimpleMessageBox(SimpleMessageBoxType type, std::string_view message)
    {
        std::string text = "Xenia GPU: ";
        text.append(message);
        vbfa::renderer_host::Log(text.c_str());
    }
    void LaunchWebBrowser(const std::string_view) {}
    void LaunchFileExplorer(const std::filesystem::path&) {}

    namespace cpu
    {
        uint64_t Processor::ExecuteInterrupt(ThreadState* thread_state, uint32_t address, uint64_t args[],
                                             size_t arg_count)
        {
            return vbfa::renderer_host::CallInterrupt(thread_state, address, args, arg_count);
        }
    }

    namespace kernel
    {
        XThread* XThread::GetCurrentThread() { return t_xthread; }

        void XThread::SetActiveCpu(uint32_t cpu)
        {
            if (thread_state_)
                vbfa::renderer_host::SetActiveCpu(thread_state_, cpu);
        }

        struct XHostThread::Impl
        {
            std::mutex lock;
            std::condition_variable cv;
            bool done = false;
        };

        XHostThread::~XHostThread() = default;

        void XHostThread::Entry(void* p)
        {
            auto* self = static_cast<XHostThread*>(p);
            auto impl = self->impl_;
            self->thread_state_ = static_cast<cpu::ThreadState*>(vbfa::renderer_host::AdoptThread(self->name_.c_str()));
            t_xthread = self;
            self->host_fn_();
            t_xthread = nullptr;
            std::lock_guard lock(impl->lock);
            impl->done = true;
            impl->cv.notify_all();
        }

        X_STATUS XHostThread::Create()
        {
            impl_ = std::make_shared<Impl>();
            vbfa::renderer_host::StartThread(&XHostThread::Entry, this, name_.c_str());
            return X_STATUS_SUCCESS;
        }

        X_STATUS XHostThread::Wait(uint32_t, uint32_t, uint32_t, uint64_t*)
        {
            if (!impl_)
                return X_STATUS_SUCCESS;
            std::unique_lock lock(impl_->lock);
            impl_->cv.wait(lock, [&] { return impl_->done; });
            return X_STATUS_SUCCESS;
        }
    }
}

// ---------------------------------------------------------------------------
// The renderer
// ---------------------------------------------------------------------------
namespace
{
    std::unique_ptr<xe::Memory> s_memory;
    std::unique_ptr<xe::cpu::Processor> s_processor;
    std::unique_ptr<xe::kernel::KernelState> s_kernel;
    std::unique_ptr<xe::gpu::GraphicsSystem> s_graphics;
    uint32_t s_resolutionScale = 1;   // rendering resolution = 1280x720 x this

    // Width / height of the main monitor (16:9 if unknown).
    float ScreenAspect()
    {
#if XE_PLATFORM_WIN32
        int x, y, w, h;
        if (!vbfa::os::GameDisplayRect(x, y, w, h))
            w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
        if (w > 0 && h > 0)
            return float(w) / float(h);
#endif
        return 16.0f / 9.0f;
    }
    const char* s_backend = "Vulkan";
    std::atomic<bool> s_running{ false };

#if XE_PLATFORM_WIN32
    HWND s_windowHwnd = nullptr;   // the game window (WindowPictureThread)
    // The game window: Xenia's Win32 window and app context, on their own UI thread.
    struct GameWindow : xe::ui::WindowListener
    {
        std::unique_ptr<xe::ui::Win32WindowedAppContext> app;
        std::unique_ptr<xe::ui::Window> window;
        std::mutex lock;
        std::condition_variable cv;
        bool ready = false, ok = false;

        void OnClosing(xe::ui::UIEvent&) override
        {
            vbfa::renderer_host::Log("Window closed: exiting");
            vbfa::renderer_host::ExitProcess();
        }

        static void Thread(void* p)
        {
            auto* self = static_cast<GameWindow*>(p);
            self->app = std::make_unique<xe::ui::Win32WindowedAppContext>(GetModuleHandleW(nullptr), SW_SHOWNORMAL);
            bool ok = self->app->Initialize();
            if (ok)
            {
                uint32_t height = s_resolutionScale >= 2 ? 1080 : 720;
                float aspect = vbfa::options::Widescreen() ? std::max(16.0f / 9.0f, ScreenAspect()) : 16.0f / 9.0f;
                self->window = xe::ui::Window::Create(*self->app, "Viking: Battle for Asgard (recompiled)", uint32_t(height * aspect + 0.5f),
                                                      height);
                ok = self->window && (self->window->AddListener(self), self->window->Open());
                if (ok)
                    s_windowHwnd = static_cast<xe::ui::Win32Window*>(self->window.get())->hwnd();
                // On the chosen display (vbfa.ini monitor): centred there, so
                // fullscreen (which uses the window's display) goes there too.
                int mx, my, mw, mh;
                if (ok && !vbfa::options::Monitor().empty() && vbfa::os::GameDisplayRect(mx, my, mw, mh))
                {
                    HWND hwnd = static_cast<xe::ui::Win32Window*>(self->window.get())->hwnd();
                    RECT r;
                    GetWindowRect(hwnd, &r);
                    int ww = std::min<int>(r.right - r.left, mw), wh = std::min<int>(r.bottom - r.top, mh);
                    SetWindowPos(hwnd, nullptr, mx + (mw - ww) / 2, my + (mh - wh) / 2, ww, wh,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
            {
                std::lock_guard l(self->lock);
                self->ready = true;
                self->ok = ok;
                self->cv.notify_all();
            }
            if (ok)
                self->app->RunMainMessageLoop();
            vbfa::renderer_host::ExitProcess();
        }

        // Repaints the window at 60 Hz from its own thread (WM_PAINT), so presentation
        // never depends on a single paint request getting through.
        static void RepaintThread(void* p)
        {
            auto* self = static_cast<GameWindow*>(p);
            // Repaint at (a little above) the guest vblank rate, so the window
            // shows every frame at 120/144 FPS too (it was a fixed 16 ms).
            auto next = std::chrono::steady_clock::now();
            for (;;)
            {
                uint32_t hz = std::max<uint32_t>(xe::gpu::vbfa_vsync_hz.load(), 60);
                // A frame held for many refreshes must be queued while the one before
                // is still up: look for it more often (nothing is drawn without one).
                if (xe::ui::vbfa_present_interval.load() > 4)
                    hz = std::max<uint32_t>(hz, 240);
                next += std::chrono::microseconds(1000000 / (hz + hz / 8));
                auto now = std::chrono::steady_clock::now();
                if (next < now)
                    next = now;
                else
                    std::this_thread::sleep_until(next);
                if (self->window)
                    self->window->RequestPaint();
#if VBFA_HAVE_D3D12
                // Every 10 s: draws skipped while their shader was compiling.
                static auto lastReport = std::chrono::steady_clock::now();
                static uint64_t reported = 0;
                if (now - lastReport > std::chrono::seconds(10))
                {
                    lastReport = now;
                    uint64_t skipped = xe::gpu::d3d12::vbfa_skipped_draws.load();
                    if (skipped != reported)
                    {
                        char text[128];
                        std::snprintf(text, sizeof(text), "Renderer: %llu draws skipped while their shaders compiled (%llu in total)",
                                      (unsigned long long)(skipped - reported), (unsigned long long)skipped);
                        vbfa::renderer_host::Log(text);
                        reported = skipped;
                    }
                }
#endif
            }
        }

        bool Open()
        {
            vbfa::renderer_host::StartThread(&GameWindow::Thread, this, "UI");
            std::unique_lock l(lock);
            cv.wait(l, [&] { return ready; });
            return ok;
        }
    };
    GameWindow* s_window = nullptr;

    // ---- Settings overlay (F1) and FPS counter, drawn with Xenia's Dear ImGui ----
    std::unique_ptr<xe::ui::ImmediateDrawer> s_immediateDrawer;
    std::unique_ptr<xe::ui::ImGuiDrawer> s_imgui;

    // The settings overlay's fonts: a real UI font rasterised large (Xenia's
    // own is a 10 px bitmap font, blurry when scaled up), regular + bold.
    constexpr float kOverlayFontPx = 32.0f;
    ImFont* s_fontRegular = nullptr;
    ImFont* s_fontBold = nullptr;
    ImFont* s_fontTitle = nullptr;   // names, in carved capitals as the game's title
    ImFont* s_fontTitleSmall = nullptr;   // the same for small sizes: shrunk that far, the large one loses its thin strokes
    void LoadOverlayFonts(ImGuiIO& io)
    {
        static const char* kRegular[] = {
            "C:\\Windows\\Fonts\\candara.ttf", "C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\arial.ttf", "C:\\Windows\\Fonts\\tahoma.ttf",
            "/usr/share/fonts/google-noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
            "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        };
        static const char* kBold[] = {
            "C:\\Windows\\Fonts\\candarab.ttf", "C:\\Windows\\Fonts\\segoeuib.ttf", "C:\\Windows\\Fonts\\arialbd.ttf", "C:\\Windows\\Fonts\\tahomabd.ttf",
            "/usr/share/fonts/google-noto/NotoSans-Bold.ttf", "/usr/share/fonts/noto/NotoSans-Bold.ttf",
            "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        };
        static const ImWchar kRanges[] = { 0x0020, 0x00FF, 0x2013, 0x2026, 0x2190, 0x2193, 0 };
        static const ImWchar kNoFigures[] = { 0x0020, 0x002F, 0x003A, 0x00FF, 0x2013, 0x2026, 0x2190, 0x2193, 0 }, kFigures[] = { 0x0030, 0x0039, 0 };
        auto load = [&](const char* const* list, size_t n, float detail = 1) -> ImFont* {
            for (size_t i = 0; i < n; i++)
                if (std::filesystem::exists(list[i]))
                {
                    ImFontConfig cfg;
                    cfg.OversampleH = 2;
                    cfg.OversampleV = 1;
                    // Candara's own figures hang below the line: Calibri's stand on it.
                    const char* figures = std::strstr(list[i], "candarab") ? "C:\\Windows\\Fonts\\calibrib.ttf" : "C:\\Windows\\Fonts\\calibri.ttf";
                    const bool swap = std::strstr(list[i], "candara") && std::filesystem::exists(figures);
                    if (ImFont* f = io.Fonts->AddFontFromFileTTF(list[i], kOverlayFontPx * detail, &cfg, swap ? kNoFigures : kRanges))
                    {
                        if (swap)
                        {
                            ImFontConfig more = cfg;
                            more.MergeMode = true;
                            io.Fonts->AddFontFromFileTTF(figures, kOverlayFontPx * detail, &more, kFigures);
                        }
                        f->Scale = 1.0f / detail;   // the same size, sharper when drawn large
                        return f;
                    }
                }
            return nullptr;
        };
        s_fontRegular = load(kRegular, sizeof(kRegular) / sizeof(kRegular[0]));
        s_fontBold = load(kBold, sizeof(kBold) / sizeof(kBold[0]));
        if (!s_fontBold)
            s_fontBold = s_fontRegular;
        static const char* kTitle[] = { "C:\\Windows\\Fonts\\candara.ttf", "C:\\Windows\\Fonts\\segoeui.ttf" };
        s_fontTitle = load(kTitle, 2, 2);
        s_fontTitleSmall = load(kTitle, 2, 0.6f);
        if (!s_fontTitle)
            s_fontTitle = s_fontBold;
        vbfa::renderer_host::Log(s_fontRegular ? "Overlay: UI font loaded" : "Overlay: no UI font found - Xenia's bitmap font");
    }
    std::atomic<bool> s_overlayOpen{ false };
    std::atomic<float> s_quitHold{ -1.0f };   // pause menu quit hint (SetQuitHold)
    class OverlayDialog;
    OverlayDialog* s_overlay = nullptr;   // UI thread only
    bool s_nisUnsupported = false;        // UI thread only

    // Achievement pop-ups and icons (UI thread only).
    constexpr double kPopupSeconds = 6.0;
    bool s_popupActive = false;
    vbfa::achievements::Achievement s_popup;
    std::chrono::steady_clock::time_point s_popupStart;
    std::map<uint32_t, std::unique_ptr<xe::ui::ImmediateTexture>> s_icons;

    xe::ui::ImmediateTexture* AchievementIcon(uint32_t imageId)
    {
        auto it = s_icons.find(imageId);
        if (it != s_icons.end())
            return it->second.get();
        std::unique_ptr<xe::ui::ImmediateTexture> texture;
        auto png = vbfa::achievements::Image(imageId);
        int w = 0, h = 0, n = 0;
        if (!png.empty() && s_immediateDrawer)
            if (stbi_uc* rgba = stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &n, 4))
            {
                texture = s_immediateDrawer->CreateTexture(uint32_t(w), uint32_t(h),
                                                           xe::ui::ImmediateTextureFilter::kLinear, false, rgba);
                stbi_image_free(rgba);
            }
        auto* raw = texture.get();
        s_icons[imageId] = std::move(texture);
        return raw;
    }

    bool PopupPending()
    {
        return s_popupActive || (vbfa::options::AchievementPopups() && vbfa::achievements::HasPopup());
    }

    // Post-processing from the options (UI thread).
    void ApplyPostProcessing()
    {
        xe::gpu::vbfa_film_grain = float(vbfa::options::FilmGrain()) / 100.0f;
        xe::gpu::vbfa_force_aniso = vbfa::options::AnisotropicFiltering();
#if VBFA_HAVE_D3D12
        xe::gpu::d3d12::vbfa_async_pipelines = vbfa::options::AsyncShaders();
        xe::gpu::d3d12::vbfa_brightness = vbfa::options::Brightness();
        xe::gpu::d3d12::vbfa_contrast = vbfa::options::Contrast();
        xe::gpu::d3d12::vbfa_gamma = vbfa::options::Gamma();
        xe::gpu::d3d12::vbfa_saturation = vbfa::options::Saturation();
        xe::gpu::d3d12::vbfa_screen_filter = vbfa::options::ScreenFilter();
        xe::gpu::d3d12::vbfa_screen_filter_strength = vbfa::options::ScreenFilterStrength();
#endif
        if (!s_graphics)
            return;
        if (auto* cp = s_graphics->command_processor())
            cp->SetDesiredSwapPostEffect(xe::gpu::CommandProcessor::SwapPostEffect(vbfa::options::Antialiasing()));
        if (auto* presenter = s_graphics->presenter())
        {
            auto config = presenter->GetGuestOutputPaintConfigFromUIThread();
            config.SetEffect(xe::ui::Presenter::GuestOutputPaintConfig::Effect(vbfa::options::Filter()));
            config.SetNisSharpness(float(vbfa::options::Sharpness()) / 100.0f);
            presenter->SetGuestOutputPaintConfigFromUIThread(config);
            s_nisUnsupported = !presenter->IsNisSupported();
        }
    }

    class OverlayDialog final : public xe::ui::ImGuiDialog
    {
    public:
        explicit OverlayDialog(xe::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}

    protected:
        void OnClose() override { s_overlay = nullptr; }

        void OnDraw(ImGuiIO& io) override
        {
            // Readable at any window size (Xenia's font is 10 px).
            float scale = std::max(1.5f, io.DisplaySize.y / 540.0f);
            // Text the size Xenia's 10 px font had at this scale (a touch larger
            // for the UI font's shorter letters).
            io.FontGlobalScale = s_fontRegular ? scale * 11.0f / kOverlayFontPx : scale;
            if (s_fontRegular)
                io.FontDefault = s_fontRegular;

            UpdateFps();
            if (vbfa::options::ShowFps())
            {
                ImGui::SetNextWindowPos(ImVec2(8 * scale, 8 * scale));
                ImGui::SetNextWindowBgAlpha(0.45f);
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.05f, 0.06f, 0.45f));
                ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.50f, 0.16f, 0.09f, 0.9f));
                ImGui::Begin("##fps", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                 ImGuiWindowFlags_NoNav);
                ImGui::TextColored(ImVec4(0.87f, 0.83f, 0.67f, 1.0f), "%.0f FPS", fps_);
                ImGui::End();
                ImGui::PopStyleColor(2);
            }

            DrawPopup(io, scale);

            if (vbfa::textentry::Active())
            {
                FeedPad(io, false);
                vbfa::textentry::Request r;
                if (vbfa::textentry::Current(r) && !r.buttons.empty())
                    DrawMessageBox(io, scale, r);
                else
                    DrawTextEntry(io, scale);
            }
            else if (s_overlayOpen)
            {
                FeedPad(io);
                DrawSettings(io, scale);
            }
            else
            {
                s_settingsShown = false;
                DrawQuitHint(io, scale);
                DrawPhoto(io, scale);
            }

            if (!vbfa::textentry::Active() && !s_overlayOpen && !vbfa::options::ShowFps() && !PopupPending() && s_quitHold < 0 &&
                !vbfa::photo::Active() && vbfa::photo::Toast().empty())
                Close();
        }

    private:
        // Controller navigation for the F1 menu: every connected controller drives it
        // (d-pad or left stick move; left / right change the lit option, as in the
        // game's menus; right or A goes from the ring to the options, B back to the
        // ring, then closes; down past the last one reaches the buttons at the foot;
        // LB / RB change section; right stick scrolls). Back +
        // Start opens and closes it (input.cpp).
        static inline int s_tabCurrent = 0, s_tabRequest = -1, s_tabCount = 1;
        static inline uint16_t s_padPrev = 0;
        static inline bool s_padFocus = false, s_settingsShown = false;
        static inline int s_rowStep = 0;            // left / right on the lit option, this frame
        static inline int s_focusRow = 0, s_focusSection = 0;   // frames left to move the cursor there
        static inline int s_sectionLit = -1;        // the ring's section under the cursor
        static inline bool s_inOptions = false;     // the cursor is in the options panel
        // The stops the controller makes going down: each option (and each line of the
        // key list), then the buttons at the foot. A stop can hold several items side by side.
        static inline int s_stopNow = -1, s_stopCount = 0;      // being drawn; last frame's number of them
        static inline int s_stopOn = -1, s_colOn = 0, s_colsOn = 1;   // where the cursor is
        static inline int s_stopWant = -1, s_colWant = 0;       // where it goes this frame
        static inline int s_pendingVert = 0;
        static inline bool s_footFromRing = false;
        static inline float s_padScroll = 0;

        static inline uint16_t s_entryPressed = 0;   // buttons just pressed, for the text entry screen
        static inline bool s_entryArmed = false;     // false until the button that opened it is let go

        // menu = false: the text entry screen, which has its own buttons.
        static void FeedPad(ImGuiIO& io, bool menu = true)
        {
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
            io.KeyRepeatDelay = 0.45f;   // a slow tap moves one row, not two
            vbfa::HostPadState p;
            if (vbfa::OverlayPadState(p))
                io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            else
                io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
            if (menu)
                s_entryArmed = false;
            else if (!s_entryArmed)
            {
                s_entryArmed = p.buttons == 0;
                p = {};
            }
            // Which way the d-pad or the left stick points: one axis at a time, so pushing
            // the stick down a little crooked doesn't also change an option.
            static int s_side = 0, s_vert = 0;
            static double s_sideNext = 0, s_vertNext = 0;
            const int reachX = s_side ? 11000 : 17000, reachY = s_vert ? 11000 : 17000;
            const bool mostlyX = std::abs(int(p.lx)) > std::abs(int(p.ly));
            int vert = (p.buttons & 0x0002) ? 1 : (p.buttons & 0x0001) ? -1
                       : !mostlyX && p.ly < -reachY ? 1 : !mostlyX && p.ly > reachY ? -1 : 0;
            int side = vert ? 0 : (p.buttons & 0x0004) ? -1 : (p.buttons & 0x0008) ? 1
                       : mostlyX && p.lx < -reachX ? -1 : mostlyX && p.lx > reachX ? 1 : 0;
            // One step when it is pressed, then repeats while held.
            const double time = ImGui::GetTime();
            auto step = [time](int now, int& before, double& next, double repeat) {
                bool fresh = now != before, go = now && (fresh || time >= next);
                if (go || fresh)
                    next = time + (fresh ? 0.4 : repeat);
                before = now;
                return go ? now : 0;
            };
            const bool sideFresh = side != s_side;
            const int goSide = step(side, s_side, s_sideNext, 0.09), goVert = step(vert, s_vert, s_vertNext, 0.12);

            // The menu has its own order: the ring, the options from top to bottom, the
            // buttons at the foot. ImGui picks whatever is nearest on the screen, which
            // jumped between them; it only moves inside an open list, a pop-up, a slider
            // being dragged and the text entry screen.
            const bool free = menu && !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
            s_rowStep = 0;
            if (free && (goSide || goVert || p.buttons))
            {
                ImGui::GetCurrentContext()->NavDisableHighlight = false;   // the controller's cursor, not the mouse's
                ImGui::GetCurrentContext()->NavDisableMouseHover = true;
            }
            if (free && s_focusRow > 0)
            {
                if (goVert)
                    s_pendingVert = goVert;   // still on its way into the options: move once there
            }
            else if (free)
            {
                const int down = goVert ? goVert : s_pendingVert, foot = s_stopCount - 1;
                s_pendingVert = 0;
                if (s_sectionLit >= 0 || s_focusSection > 0 || s_stopOn < 0)   // the ring (or nowhere: back to it)
                {
                    if (s_sectionLit < 0 && !s_focusSection)
                    {
                        if (down || goSide)
                            s_focusSection = 2;
                    }
                    else if (down > 0 && s_tabCurrent == s_tabCount - 1)
                    {
                        s_focusSection = 0;
                        s_stopWant = foot, s_colWant = 0, s_footFromRing = true;
                    }
                    else if (down && s_tabCurrent + down >= 0)
                    {
                        s_tabCurrent += down;
                        s_focusSection = 2;
                    }
                    else if (goSide > 0 && sideFresh)
                        s_focusRow = 2;
                }
                else if (down)
                {
                    if (down < 0 && s_stopOn == foot && (s_footFromRing || foot == 0))
                        s_focusSection = 2;
                    else if (s_stopOn + down >= 0 && s_stopOn + down <= foot)
                    {
                        s_stopWant = s_stopOn + down, s_colWant = s_stopOn == foot ? 0 : s_colOn;
                        s_footFromRing = false;
                    }
                }
                else if (goSide && s_rowFocusNext)
                    s_rowStep = goSide;
                else if (goSide)
                    s_stopWant = s_stopOn, s_colWant = std::clamp(s_colOn + goSide, 0, s_colsOn - 1);
            }
            const bool guided = menu && !free;
            io.AddKeyEvent(ImGuiKey_GamepadFaceDown, (p.buttons & 0x1000) != 0);
            io.AddKeyEvent(ImGuiKey_GamepadFaceRight, menu && (p.buttons & 0x2000) != 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadUp, (guided || !menu) && goVert < 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadDown, (guided || !menu) && goVert > 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, (guided || !menu) && goSide < 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadRight, (guided || !menu) && goSide > 0);
            // The right stick scrolls the options (a list that is open: as the mouse wheel).
            s_padScroll = free && std::abs(int(p.ry)) > 9000 ? -p.ry / 32767.0f * ImGui::GetFontSize() * 40 * io.DeltaTime : 0.0f;
            if (!free && std::abs(int(p.ry)) > 9000)
                io.AddMouseWheelEvent(0, p.ry / 32767.0f * 0.35f);

            uint16_t pressed = p.buttons & ~s_padPrev;
            s_padPrev = p.buttons;
            s_entryPressed = menu ? 0 : pressed;
            if (!menu)
                return;
            if (pressed & 0x0100)   // LB
                s_tabRequest = (s_tabCurrent + s_tabCount - 1) % s_tabCount;
            if (pressed & 0x0200)   // RB
                s_tabRequest = (s_tabCurrent + 1) % s_tabCount;
            if (pressed & 0x0300)
                s_focusSection = 2;
            // B with nothing open or being edited: back to the ring, or close the menu.
            if ((pressed & 0x2000) && free)
            {
                if (s_inOptions || s_stopOn >= 0)
                    s_focusSection = 2;
                else
                    vbfa::renderer::ToggleOverlay();
            }
            if (pressed)
                s_padFocus = true;
        }

        void UpdateFps()
        {
            auto now = std::chrono::steady_clock::now();
            uint32_t frames = s_graphics && s_graphics->command_processor() ? s_graphics->command_processor()->vbfa_swap_count() : 0;
            double dt = std::chrono::duration<double>(now - fpsStart_).count();
            if (dt >= 0.5)
            {
                fps_ = (frames - fpsFrames_) / dt;
                fpsFrames_ = frames;
                fpsStart_ = now;
            }
        }

        void DrawPopup(ImGuiIO& io, float scale)
        {
            if (!s_popupActive)
            {
                if (!vbfa::options::AchievementPopups())
                {
                    vbfa::achievements::Achievement skip;
                    while (vbfa::achievements::PopPopup(skip)) {}
                    return;
                }
                if (!vbfa::achievements::PopPopup(s_popup))
                    return;
                s_popupActive = true;
                s_popupStart = std::chrono::steady_clock::now();
            }
            double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_popupStart).count();
            if (t >= kPopupSeconds)
            {
                s_popupActive = false;
                return;
            }
            float alpha = float(std::min({ t / 0.3, (kPopupSeconds - t) / 0.5, 1.0 }));
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8 * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2 * scale);   // a teal edge (as the launcher)
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.48f, 0.32f, 0.9f));
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 24 * scale), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.85f);
            ImGui::Begin("##achievement", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoSavedSettings);
            if (auto* icon = AchievementIcon(s_popup.imageId))
            {
                float size = 40 * scale;
                ImGui::Image(reinterpret_cast<ImTextureID>(icon), ImVec2(size, size));
                ImGui::SameLine();
            }
            ImGui::BeginGroup();
            ImGui::TextColored(ImVec4(1.0f, 0.48f, 0.32f, 1.0f), "Achievement unlocked - %uG", s_popup.gamerscore);
            ImGui::TextUnformatted(s_popup.name.c_str());
            if (!s_popup.description.empty())
                ImGui::TextDisabled("%s", s_popup.description.c_str());
            ImGui::EndGroup();
            ImGui::End();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(3);
        }

        void DrawAchievements(float scale)
        {
            auto list = vbfa::achievements::List();
            if (list.empty())
            {
                ImGui::TextDisabled("No achievement data found in default.xex");
                return;
            }
            uint32_t unlocked = 0, score = 0, total = 0;
            for (auto& a : list)
            {
                total += a.gamerscore;
                if (a.unlocked)
                {
                    unlocked++;
                    score += a.gamerscore;
                }
            }
            BeginRows("achievements");
            char summary[64];
            std::snprintf(summary, sizeof(summary), "%u of %zu   %u / %uG", unlocked, list.size(), score, total);
            Row("Unlocked");
            {
                // A bar for the score under the count.
                ImVec2 at(s_valueX, s_rowAt.y - ImGui::GetFontSize() * 0.12f);
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddText(ImVec2(s_valueX + ImGui::GetFontSize() * 1.4f, s_rowAt.y - ImGui::GetFontSize() * 1.48f),
                            kWhite, summary);
                if (total)
                    dl->AddLine(at, ImVec2(at.x + s_valueW * score / total, at.y), kIce, std::max(2.0f, ImGui::GetFontSize() * 0.15f));
            }
            bool popups = vbfa::options::AchievementPopups();
            if (RowCheck("Pop-ups", &popups, "Shows a pop-up when you unlock an achievement."))
                vbfa::options::SetAchievementPopups(popups);
            EndRows();
            ImGui::Spacing();
            ImGui::BeginChild("##achievements", ImVec2(0, 0), true, ImGuiWindowFlags_NoNav);
            Scroll();
            for (auto& a : list)
            {
                if (auto* icon = AchievementIcon(a.imageId))
                {
                    ImVec4 tint = a.unlocked ? ImVec4(1, 1, 1, 1) : ImVec4(0.35f, 0.35f, 0.35f, 1);
                    ImGui::Image(reinterpret_cast<ImTextureID>(icon), ImVec2(28 * scale, 28 * scale), ImVec2(0, 0),
                                 ImVec2(1, 1), tint);
                    ImGui::SameLine();
                }
                ImGui::BeginGroup();
                bool hide = !a.unlocked && a.secret;
                if (a.unlocked)
                    ImGui::Text("%s  (%uG)", a.name.c_str(), a.gamerscore);
                else
                    ImGui::TextDisabled("%s  (%uG)", hide ? "Secret achievement" : a.name.c_str(), a.gamerscore);
                const std::string& text = a.unlocked ? a.description : a.lockedDescription;
                if (!hide && !text.empty())
                    ImGui::TextDisabled("%s", text.c_str());
                if (a.unlocked && a.unlockTime)
                {
                    std::time_t t = std::time_t(a.unlockTime);
                    char when[32] = {};
                    if (std::tm* tm = std::localtime(&t))
                        std::strftime(when, sizeof(when), "%d %b %Y %H:%M", tm);
                    ImGui::TextDisabled("Unlocked %s", when);
                }
                ImGui::EndGroup();
            }
            ImGui::EndChild();
        }

        static void Scroll()   // the right stick, in the window being drawn
        {
            if (s_padScroll != 0)
                ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + s_padScroll, 0.0f, ImGui::GetScrollMaxY()));
        }

        // Keyboard bindings: click an action, press a key. Right click clears it.
        static void DrawKeyboard()
        {
            namespace kb = vbfa::keybinds;
            static int capture = -1;
            static bool held[kb::kKeyCount];
            const bool openKeys = ImGui::CollapsingHeader("Keyboard and mouse bindings");
            Stop();
            if (!openKeys)
            {
                capture = -1;
                return;
            }
#if XE_PLATFORM_WIN32
            if (capture >= 0)
            {
                // The first key that goes down after the click (keys already held,
                // like the Enter that pressed the button, don't count).
                for (int k = 0; k < kb::kKeyCount; k++)
                {
                    bool down = (GetAsyncKeyState(kb::kKeys[k].vk) & 0x8000) != 0;
                    if (down && !held[k] && capture >= 0)
                    {
                        vbfa::options::SetKeyBinding(capture, kb::kKeys[k].name);
                        capture = -1;
                    }
                    held[k] = down;
                }
            }
#endif
            if (ImGui::BeginTable("keys", 4, ImGuiTableFlags_SizingFixedFit))
            {
                for (int i = 0; i < kb::kActionCount; i++)
                {
                    if (i % 2 == 0)
                        ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(kb::kActions[i].label);
                    ImGui::TableNextColumn();
                    std::string keys = vbfa::options::KeyBinding(i);
                    std::string text = capture == i ? "Press a key..." : keys.empty() ? "NONE" : keys;
                    text += "##key" + std::to_string(i);
                    if (ImGui::Button(text.c_str(), ImVec2(ImGui::GetFontSize() * 9, 0)))
                    {
                        capture = capture == i ? -1 : i;
#if XE_PLATFORM_WIN32
                        for (int k = 0; k < kb::kKeyCount; k++)
                            held[k] = (GetAsyncKeyState(kb::kKeys[k].vk) & 0x8000) != 0;
#endif
                    }
                    Stop(i % 2);
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                    {
                        vbfa::options::SetKeyBinding(i, "NONE");
                        capture = -1;
                    }
                }
                ImGui::EndTable();
            }
            // Mouse buttons: each presses a controller button.
            ImGui::Spacing();
            ImGui::TextDisabled("Mouse buttons");
            if (ImGui::BeginTable("mouse", 4, ImGuiTableFlags_SizingFixedFit))
            {
                for (int b = 0; b < 5; b++)
                {
                    if (b % 2 == 0)
                        ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(kb::kMouseButtons[b].label);
                    ImGui::TableNextColumn();
                    std::string bound = vbfa::options::MouseBinding(b);
                    int pick = 0;
                    for (int c = 0; c < kb::kPadChoiceCount; c++)
                        if (bound == kb::kPadChoices[c].name)
                            pick = c;
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
                    std::string id = "##mouse" + std::to_string(b);
                    const bool openList = ImGui::BeginCombo(id.c_str(), kb::kPadChoices[pick].label);
                    if (!openList)
                        Stop(b % 2);
                    else
                    {
                        if (b % 2 == 0)
                            s_stopNow++;   // counted, so the order doesn't shift while the list is open
                        for (int c = 0; c < kb::kPadChoiceCount; c++)
                            if (ImGui::Selectable(kb::kPadChoices[c].label, c == pick))
                                vbfa::options::SetMouseBinding(b, kb::kPadChoices[c].name);
                        ImGui::EndCombo();
                    }
                }
                ImGui::EndTable();
            }
            if (ImGui::Button("Reset keyboard and mouse to defaults"))
            {
                for (int i = 0; i < kb::kActionCount; i++)
                    vbfa::options::SetKeyBinding(i, kb::kActions[i].fallback);
                for (int b = 0; b < 5; b++)
                    vbfa::options::SetMouseBinding(b, kb::kMouseButtons[b].fallback);
                capture = -1;
            }
            Stop();
            ImGui::SameLine();
            ImGui::TextDisabled("Click, then press a key; right click clears. Two keys: vbfa.ini key_* = Q, F");
        }

        // Photo mode's controls (bottom left) and messages such as "Screenshot saved"
        // (top middle). Screenshots are taken from the game's output, without these.
        static void DrawPhoto(ImGuiIO& io, float scale)
        {
            std::string toast = vbfa::photo::Toast();
            auto st = vbfa::photo::GetStatus();
            if (!st.active && toast.empty())
                return;
            ApplyStyle(scale);
            float em = ImGui::GetFontSize();
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings;
            if (!toast.empty())
            {
                ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, em * 1.5f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
                ImGui::SetNextWindowBgAlpha(0.85f);
                ImGui::Begin("##toast", nullptr, flags);
                ImGui::TextUnformatted(toast.c_str());
                ImGui::End();
            }
            if (!st.active)
                return;
            ImGui::SetNextWindowPos(ImVec2(em, io.DisplaySize.y - em), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
            ImGui::SetNextWindowBgAlpha(0.55f);
            ImGui::Begin("##photo", nullptr, flags);
            ImGui::TextColored(ImVec4(1.0f, 0.48f, 0.32f, 1.0f), "PHOTO MODE");
            ImGui::SameLine();
            ImGui::TextDisabled("  FOV %.0f%s", st.fov, st.fast ? "  - fast" : "");
            ImGui::Spacing();
            auto row = [](const char* what, const char* keys, const char* pad) {
                ImGui::TextUnformatted(what);
                ImGui::SameLine(ImGui::GetFontSize() * 7);
                ImGui::TextDisabled("%s", keys);
                ImGui::SameLine(ImGui::GetFontSize() * 17);
                ImGui::TextDisabled("%s", pad);
            };
            row("Move", "WASD", "Left stick");
            row("Look", "Mouse", "Right stick");
            row("Up / down", "E / Q", "RB / LB");
            row("Faster", "Hold Shift", "Hold L3");
            row("Zoom in / out", "Left / right click", "RT / LT");
            row(st.hudHidden ? "Show HUD" : "Hide HUD", "Y", "Y");
            row("Screenshot", "Space or F12", "A");
            row("Reset camera", "X", "X");
            row("Exit", "Esc or F5", "B or L3 + R3");
            ImGui::End();
        }

        // Pause menu: "Hold Back to quit to desktop", with the hold's progress.
        static void DrawQuitHint(ImGuiIO& io, float scale)
        {
            float progress = s_quitHold;
            if (progress < 0)
                return;
            ApplyStyle(scale);
            float em = ImGui::GetFontSize();
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - em * 2.5f), ImGuiCond_Always,
                                    ImVec2(0.5f, 1.0f));
            ImGui::SetNextWindowBgAlpha(progress > 0 ? 0.9f : 0.6f);
            ImGui::Begin("##quit", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings);
            // A small "exit door" icon: a frame with an arrow out of it.
            ImDrawList* draw = ImGui::GetWindowDrawList();
            ImVec2 p = ImGui::GetCursorScreenPos();
            float s = em, t = std::max(1.0f, em * 0.09f);
            ImU32 col = ImGui::GetColorU32(progress > 0 ? ImVec4(1.0f, 0.48f, 0.32f, 1.0f) : ImVec4(0.92f, 0.92f, 0.93f, 1.0f));
            draw->AddLine(ImVec2(p.x + s * 0.55f, p.y + s * 0.1f), ImVec2(p.x + s * 0.1f, p.y + s * 0.1f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.1f, p.y + s * 0.1f), ImVec2(p.x + s * 0.1f, p.y + s * 0.9f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.1f, p.y + s * 0.9f), ImVec2(p.x + s * 0.55f, p.y + s * 0.9f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.38f, p.y + s * 0.5f), ImVec2(p.x + s * 0.95f, p.y + s * 0.5f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.75f, p.y + s * 0.3f), ImVec2(p.x + s * 0.95f, p.y + s * 0.5f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.75f, p.y + s * 0.7f), ImVec2(p.x + s * 0.95f, p.y + s * 0.5f), col, t);
            ImGui::Dummy(ImVec2(s, s));
            ImGui::SameLine();
            auto pads = vbfa::ConnectedControllers();
            bool keyboard = std::all_of(pads.begin(), pads.end(), [](const std::string& n) { return n.empty(); });
            ImGui::Text("Hold %s to quit to desktop", keyboard ? "Backspace" : "Back");
            if (progress > 0)
            {
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(1.0f, 0.48f, 0.32f, 1.0f));
                ImGui::ProgressBar(std::min(progress, 1.0f), ImVec2(-FLT_MIN, em * 0.3f), "");
                ImGui::PopStyleColor();
            }
            ImGui::End();
        }

        // ---- Settings window (F1) ----
        // Tabs of label / control rows; longer explanations are in (?) tooltips.

        // The overlay's look; sizes follow the font scale (the text is scaled
        // with FontGlobalScale, which leaves padding and rounding alone).
        static void ApplyStyle(float scale)
        {
            static float applied = 0;
            if (applied == scale)
                return;
            applied = scale;
            ImGuiStyle& st = ImGui::GetStyle();
            st = ImGuiStyle();
            // Square and thin-lined, as the game's own menus.
            st.WindowRounding = 0;
            st.ChildRounding = 0;
            st.FrameRounding = 0;
            st.PopupRounding = 0;
            st.GrabRounding = 0;
            st.TabRounding = 0;
            st.ScrollbarRounding = 0;
            st.ScrollbarSize = 8;
            st.PopupBorderSize = 1;
            st.WindowBorderSize = 0;
            st.FrameBorderSize = 0;
            st.WindowPadding = ImVec2(14, 12);
            st.FramePadding = ImVec2(8, 4);
            st.ItemSpacing = ImVec2(10, 6);
            st.ItemInnerSpacing = ImVec2(6, 4);
            st.WindowTitleAlign = ImVec2(0.5f, 0.5f);
            ImVec4* c = st.Colors;
            // Dark glass, silver and the title plate's blue (as launcher/theme.h).
            auto rgb = [](int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); };
            const ImVec4 bg = rgb(18, 15, 11, 0.97f), panel = rgb(38, 40, 42), panelHi = rgb(24, 84, 118),
                         accent = rgb(60, 146, 188), accentHi = rgb(168, 214, 232), text = rgb(236, 236, 230),
                         dim = rgb(178, 184, 188), deep = rgb(20, 68, 98);
            c[ImGuiCol_Text] = text;
            c[ImGuiCol_TextDisabled] = dim;
            c[ImGuiCol_WindowBg] = bg;
            c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_PopupBg] = rgb(18, 15, 11, 0.98f);
            c[ImGuiCol_Border] = rgb(150, 156, 154, 0.5f);
            c[ImGuiCol_FrameBg] = panel;
            c[ImGuiCol_FrameBgHovered] = panelHi;
            c[ImGuiCol_FrameBgActive] = panelHi;
            c[ImGuiCol_TitleBg] = bg;
            c[ImGuiCol_TitleBgActive] = bg;
            c[ImGuiCol_TitleBgCollapsed] = bg;
            c[ImGuiCol_CheckMark] = accentHi;
            c[ImGuiCol_SliderGrab] = accent;
            c[ImGuiCol_SliderGrabActive] = accentHi;
            c[ImGuiCol_Button] = panel;
            c[ImGuiCol_ButtonHovered] = panelHi;
            c[ImGuiCol_ButtonActive] = deep;
            c[ImGuiCol_Header] = panel;
            c[ImGuiCol_HeaderHovered] = panelHi;
            c[ImGuiCol_HeaderActive] = deep;
            c[ImGuiCol_Separator] = rgb(112, 118, 124);
            c[ImGuiCol_Tab] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_TabHovered] = panelHi;
            c[ImGuiCol_TabActive] = deep;
            c[ImGuiCol_TabUnfocused] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_TabUnfocusedActive] = deep;
            c[ImGuiCol_PlotHistogram] = accent;
            c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_ScrollbarGrab] = panel;
            c[ImGuiCol_ScrollbarGrabHovered] = panelHi;
            c[ImGuiCol_ScrollbarGrabActive] = accent;
            c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
            c[ImGuiCol_NavHighlight] = accentHi;   // the controller's cursor
            st.ScaleAllSizes(scale / 1.5f);
        }

        // ---- Drawing in the style of the game's own Options and Pause screens ----
        // A band of brushed silver with a frieze of knots along it; the title on a blue plate
        // between two gems with knotted horns; a dark, see-through panel in thin double lines
        // with a knot at each corner; names on the right of their half and values on the left
        // of theirs; a pale band with a fine line above and below behind the chosen row; bars
        // of white silver with a knot at either end.
        static constexpr ImU32 kBlack = IM_COL32(8, 7, 6, 255), kSilver = IM_COL32(196, 204, 210, 255), kSilverDim = IM_COL32(112, 118, 124, 255),
                               kBone = IM_COL32(236, 236, 230, 255), kWhite = IM_COL32(255, 255, 255, 255), kBlue = IM_COL32(24, 96, 140, 255),
                               kBlueDeep = IM_COL32(9, 44, 72, 255), kIce = IM_COL32(168, 214, 232, 255), kGlow = IM_COL32(150, 172, 170, 255),
                               kFire = IM_COL32(222, 96, 36, 255);
        static ImU32 Fade(ImU32 c, float a)
        {
            return (c & ~IM_COL32_A_MASK) | (ImU32(((c >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(a, 0.0f, 1.0f)) << IM_COL32_A_SHIFT);
        }
        // Left to right / top to bottom.
        static void Across(ImDrawList* dl, ImVec2 lo, ImVec2 hi, ImU32 c0, ImU32 c1) { dl->AddRectFilledMultiColor(lo, hi, c0, c1, c1, c0); }
        static void Down(ImDrawList* dl, ImVec2 lo, ImVec2 hi, ImU32 c0, ImU32 c1) { dl->AddRectFilledMultiColor(lo, hi, c0, c0, c1, c1); }
        static float Line(float em) { return std::max(1.0f, std::floor(em / 16.0f)); }
        // Repeatable noise, 0 to 1.
        static float Noise(int n)
        {
            uint32_t h = uint32_t(n) * 0x9E3779B1u;
            h = (h ^ (h >> 15)) * 0x85EBCA6Bu;
            return float((h ^ (h >> 13)) & 0xFFFF) / 65535.0f;
        }
        // Behind the chosen item: a pale band that dies away at both ends, a fine line on
        // each edge.
        static void Lit(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float a = 1.0f)
        {
            const float u = std::max(1.0f, (hi.y - lo.y) / 26.0f), mid = (lo.x + hi.x) * 0.5f, in = (hi.x - lo.x) * 0.30f;
            auto band = [&](float y0, float y1, ImU32 c) {
                Across(dl, ImVec2(lo.x, y0), ImVec2(mid - in, y1), Fade(c, 0), c);
                dl->AddRectFilled(ImVec2(mid - in, y0), ImVec2(mid + in, y1), c);
                Across(dl, ImVec2(mid + in, y0), ImVec2(hi.x, y1), c, Fade(c, 0));
            };
            band(lo.y, hi.y, Fade(kGlow, 0.26f * a));
            band(lo.y, lo.y + u, Fade(kIce, 0.62f * a));
            band(hi.y - u, hi.y, Fade(kIce, 0.62f * a));
        }
        // A knot of three loops, one line going over and under itself.
        static void Knot(ImDrawList* dl, ImVec2 c, float r, float turn, ImU32 col, float alpha = 1.0f)
        {
            constexpr int n = 60;
            ImVec2 p[n + 1];
            const float k = r / 2.9f, ct = std::cos(turn), st = std::sin(turn);
            for (int i = 0; i <= n; i++)
            {
                const float t = i * 6.2831853f / n, x = (std::sin(t) + 2 * std::sin(2 * t)) * k, y = (std::cos(t) - 2 * std::cos(2 * t)) * k;
                p[i] = ImVec2(c.x + x * ct - y * st, c.y + x * st + y * ct);
            }
            const float w = std::max(1.0f, r * 0.17f);
            dl->AddPolyline(p, n, Fade(kBlack, alpha), ImDrawFlags_Closed, w * 2.4f);
            dl->AddPolyline(p, n, Fade(col, alpha), ImDrawFlags_Closed, w);
            // The strands that pass over: drawn again on their own dark edge.
            for (int cross = 0; cross < 3; cross++)
            {
                const int at = 5 + cross * 20;
                dl->AddPolyline(p + at - 4, 9, Fade(kBlack, alpha), 0, w * 2.4f);
                dl->AddPolyline(p + at - 5, 11, Fade(col, alpha), 0, w);
            }
        }
        // A curved blade: thick in its middle, a point at each end.
        static void Blade(ImDrawList* dl, ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, float width, ImU32 dark, ImU32 light)
        {
            constexpr int n = 18;
            for (int pass = 0; pass < 2; pass++)
            {
                const float w = pass ? width * 0.55f : width;
                ImVec2 l0, r0;
                for (int i = 0; i <= n; i++)
                {
                    const float t = float(i) / n, q = 1 - t;
                    const ImVec2 p(q * q * q * a.x + 3 * q * q * t * b.x + 3 * q * t * t * c.x + t * t * t * d.x,
                                   q * q * q * a.y + 3 * q * q * t * b.y + 3 * q * t * t * c.y + t * t * t * d.y);
                    const float dx = 3 * q * q * (b.x - a.x) + 6 * q * t * (c.x - b.x) + 3 * t * t * (d.x - c.x),
                                dy = 3 * q * q * (b.y - a.y) + 6 * q * t * (c.y - b.y) + 3 * t * t * (d.y - c.y);
                    const float len = std::max(0.001f, std::sqrt(dx * dx + dy * dy)), half = w * 0.5f * std::sin(3.14159f * std::pow(t, 0.7f));
                    const ImVec2 l(p.x - dy / len * half, p.y + dx / len * half), r(p.x + dy / len * half, p.y - dx / len * half);
                    if (i)
                        dl->AddQuadFilled(l0, l, r, r0, pass ? light : dark);
                    l0 = l, r0 = r;
                }
            }
        }
        // The horned knot beside a gem, reaching out in direction dir.
        static void Horns(ImDrawList* dl, ImVec2 c, float r, float dir)
        {
            auto at = [&](float x, float y) { return ImVec2(c.x + dir * x * r, c.y + y * r); };
            const ImU32 dark = IM_COL32(22, 25, 30, 255), light = IM_COL32(120, 128, 136, 255), light2 = IM_COL32(168, 176, 184, 255);
            Blade(dl, at(0.8f, -0.35f), at(2.0f, -1.25f), at(3.2f, 0.9f), at(5.4f, 0.50f), r * 0.62f, dark, light);
            Blade(dl, at(0.8f, 0.45f), at(2.0f, 1.25f), at(3.0f, -1.0f), at(4.5f, -0.25f), r * 0.58f, dark, light2);
            Blade(dl, at(1.6f, -0.75f), at(2.8f, -0.95f), at(3.7f, -0.1f), at(3.9f, 0.85f), r * 0.50f, dark, light);
            Blade(dl, at(1.5f, 0.80f), at(2.4f, 0.85f), at(3.1f, 0.0f), at(3.6f, -0.95f), r * 0.46f, dark, light2);
        }
        // A blue stone in a silver ring.
        static void Gem(ImDrawList* dl, ImVec2 c, float r)
        {
            dl->AddCircleFilled(ImVec2(c.x, c.y + r * 0.10f), r * 1.10f, IM_COL32(0, 0, 0, 150), 48);
            dl->AddCircleFilled(c, r * 1.04f, IM_COL32(26, 28, 32, 255), 48);
            for (int i = 0; i < 40; i++)   // the ring, lit from above
            {
                const float t0 = i * 0.1570796f, t1 = t0 + 0.17f, k = 0.5f - 0.5f * std::sin(t0 + 0.08f);
                const int v = int(74 + 166 * k);
                dl->PathArcTo(c, r * 0.86f, t0, t1, 3);
                dl->PathStroke(IM_COL32(v, v + 3, v + 6, 255), 0, r * 0.24f);
            }
            for (int i = 0; i < 10; i++)   // the stone, lighter towards its lower right
            {
                const float k = i / 9.0f;
                dl->AddCircleFilled(ImVec2(c.x + r * 0.16f * k, c.y + r * 0.18f * k), r * 0.74f * (1 - 0.72f * k),
                                    IM_COL32(int(8 + 26 * k), int(28 + 66 * k), int(40 + 72 * k), 255), 40);
            }
            Blade(dl, ImVec2(c.x - r * 0.52f, c.y - r * 0.02f), ImVec2(c.x - r * 0.45f, c.y - r * 0.55f), ImVec2(c.x + r * 0.05f, c.y - r * 0.62f),
                  ImVec2(c.x + r * 0.34f, c.y - r * 0.42f), r * 0.20f, IM_COL32(170, 214, 226, 90), IM_COL32(220, 244, 250, 120));
        }
        // Brushed silver.
        static void Brushed(ImDrawList* dl, ImVec2 lo, ImVec2 hi, ImU32 top, ImU32 bottom, float em, int seed)
        {
            Down(dl, lo, hi, top, bottom);
            const float w = hi.x - lo.x, h = hi.y - lo.y, u = Line(em);
            dl->PushClipRect(lo, hi, true);
            for (int i = 0; i < 46; i++)
            {
                const float x = lo.x + (Noise(seed + i * 4) * 1.3f - 0.3f) * w, y = std::floor(lo.y + Noise(seed + i * 4 + 1) * h), len = em * (6 + 22 * Noise(seed + i * 4 + 2));
                dl->AddRectFilled(ImVec2(x, y), ImVec2(x + len, y + u), i & 1 ? IM_COL32(255, 255, 255, 34) : IM_COL32(30, 36, 44, 30));
            }
            dl->PopClipRect();
        }
        // The band across the top of a page: light on silver, the frieze, silver, a blue edge.
        // Returns where the middle of a title goes.
        static float Band(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float em)
        {
            const float h = hi.y - lo.y, u = Line(em), a = std::floor(lo.y + h * 0.30f), b = std::floor(lo.y + h * 0.48f), e = hi.y - u * 3;
            Down(dl, lo, ImVec2(hi.x, a), IM_COL32(246, 250, 252, 255), IM_COL32(150, 166, 180, 255));
            {   // the sweep of light over the top
                const float x0 = lo.x + (hi.x - lo.x) * 0.05f, x1 = hi.x - (hi.x - lo.x) * 0.22f;
                Across(dl, lo, ImVec2(x0 + em * 4, a), IM_COL32(74, 92, 110, 190), IM_COL32(74, 92, 110, 0));
                Across(dl, ImVec2(x1, lo.y), ImVec2(hi.x, a), IM_COL32(74, 92, 110, 0), IM_COL32(74, 92, 110, 190));
            }
            // The frieze: a running knot in dark metal, a blue line above and below it.
            dl->AddRectFilled(ImVec2(lo.x, a), ImVec2(hi.x, b), IM_COL32(30, 35, 42, 255));
            dl->PushClipRect(ImVec2(lo.x, a), ImVec2(hi.x, b), true);
            const float mid = (a + b) * 0.5f, half = (b - a) * 0.30f, cell = std::max(3.0f, half * 2.6f), w = std::max(1.0f, half * 0.42f);
            for (float x = lo.x; x < hi.x + cell; x += cell)
            {
                dl->AddBezierCubic(ImVec2(x, mid - half), ImVec2(x + cell * 0.6f, mid - half), ImVec2(x + cell * 0.4f, mid + half), ImVec2(x + cell, mid + half), IM_COL32(150, 160, 170, 255), w, 8);
                dl->AddBezierCubic(ImVec2(x, mid + half), ImVec2(x + cell * 0.5f, mid + half), ImVec2(x + cell * 0.2f, mid), ImVec2(x + cell * 0.36f, mid - half * 0.1f), IM_COL32(104, 114, 124, 255), w, 6);
            }
            dl->PopClipRect();
            for (float y : { a, b })
                dl->AddRectFilled(ImVec2(lo.x, y - u), ImVec2(hi.x, y + u), IM_COL32(62, 96, 122, 255));
            Brushed(dl, ImVec2(lo.x, b + u), ImVec2(hi.x, e), IM_COL32(196, 202, 206, 255), IM_COL32(138, 144, 150, 255), em, 70);
            dl->AddRectFilled(ImVec2(lo.x, e), ImVec2(hi.x, e + u), IM_COL32(40, 86, 116, 255));
            dl->AddRectFilled(ImVec2(lo.x, e + u), ImVec2(hi.x, e + u * 2), IM_COL32(226, 240, 246, 255));
            dl->AddRectFilled(ImVec2(lo.x, e + u * 2), hi, IM_COL32(18, 32, 44, 255));
            Down(dl, ImVec2(lo.x, hi.y), ImVec2(hi.x, hi.y + em * 0.7f), IM_COL32(0, 0, 0, 150), IM_COL32(0, 0, 0, 0));
            return (b + e) * 0.5f;
        }
        // The blue plate on the band, between its gems. y, half: its middle and half its height.
        static void Plate(ImDrawList* dl, float x, float y, float halfW, float half, float em)
        {
            const float u = Line(em);
            const ImVec2 lo(x - halfW, y - half), hi(x + halfW, y + half);
            for (float side : { -1.0f, 1.0f })
                Horns(dl, ImVec2(x + side * halfW, y), half * 1.18f, side);
            Down(dl, lo, ImVec2(hi.x, y), IM_COL32(10, 52, 82, 255), IM_COL32(20, 84, 122, 255));
            Down(dl, ImVec2(lo.x, y), hi, IM_COL32(20, 84, 122, 255), IM_COL32(12, 62, 94, 255));
            dl->PushClipRect(lo, hi, true);
            const float grain = std::max(1.0f, em * 0.09f);
            for (int i = 0; i < 260; i++)   // cloth-like grain
            {
                const float gx = lo.x + Noise(i * 3 + 9000) * (hi.x - lo.x), gy = lo.y + Noise(i * 3 + 9001) * (hi.y - lo.y);
                dl->AddRectFilled(ImVec2(gx, gy), ImVec2(gx + grain * (1 + 2 * Noise(i * 3 + 9002)), gy + grain), i & 1 ? IM_COL32(96, 176, 214, 38) : IM_COL32(0, 14, 28, 60));
            }
            dl->PopClipRect();
            dl->AddRectFilled(lo, ImVec2(hi.x, lo.y + u), IM_COL32(8, 24, 38, 255));
            dl->AddRectFilled(ImVec2(lo.x, hi.y - u), hi, IM_COL32(150, 204, 226, 255));
            for (float side : { -1.0f, 1.0f })
                Gem(dl, ImVec2(x + side * halfW, y), half * 1.18f);
        }
        // Two thin lines, dark outside and lighter inside, with a knot at each corner.
        static void Frame(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float em, float knot)
        {
            const float u = Line(em), in = std::floor(em * 0.32f);
            dl->AddRect(lo, hi, IM_COL32(0, 0, 0, 230), 0, 0, u * 2);
            dl->AddRect(ImVec2(lo.x + in, lo.y + in), ImVec2(hi.x - in, hi.y - in), IM_COL32(0, 0, 0, 200), 0, 0, u);
            dl->AddRect(ImVec2(lo.x + in + u, lo.y + in + u), ImVec2(hi.x - in - u, hi.y - in - u), IM_COL32(150, 156, 154, 70), 0, 0, u);
            if (knot > 0)
                for (int i = 0; i < 4; i++)
                    Knot(dl, ImVec2(i & 1 ? hi.x - in * 0.5f : lo.x + in * 0.5f, i & 2 ? hi.y - in * 0.5f : lo.y + in * 0.5f), knot,
                         (i & 1 ? 0.7853982f : -0.7853982f) * (i & 2 ? 3.0f : 1.0f), IM_COL32(150, 154, 152, 255));
        }
        // The dark, see-through panel the options are on.
        static void Panel(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float em, int alpha = 150)
        {
            const float mid = (lo.y + hi.y) * 0.5f;
            Down(dl, lo, ImVec2(hi.x, mid), IM_COL32(6, 5, 4, alpha), IM_COL32(20, 17, 13, alpha));
            Down(dl, ImVec2(lo.x, mid), hi, IM_COL32(20, 17, 13, alpha), IM_COL32(6, 5, 4, alpha));
            Frame(dl, lo, hi, em, em * 0.62f);
        }
        // The bar across the foot, for the prompts.
        static void Foot(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float em)
        {
            const float u = Line(em), mid = (lo.y + hi.y) * 0.5f;
            dl->AddRectFilled(lo, hi, IM_COL32(6, 5, 4, 175));
            for (float y : { lo.y, hi.y - u * 2 })
            {
                dl->AddRectFilled(ImVec2(lo.x, y), ImVec2(hi.x, y + u * 2), IM_COL32(0, 0, 0, 220));
                dl->AddRectFilled(ImVec2(lo.x, y == lo.y ? y + u * 2 : y - u), ImVec2(hi.x, y == lo.y ? y + u * 3 : y), IM_COL32(150, 156, 154, 70));
            }
            Knot(dl, ImVec2(lo.x, mid), em * 0.62f, -1.5707963f, IM_COL32(150, 154, 152, 255));
            Knot(dl, ImVec2(hi.x, mid), em * 0.62f, 1.5707963f, IM_COL32(150, 154, 152, 255));
        }
        // A button: a small blue plate in a silver edge, lighter when chosen.
        static void Key(ImDrawList* dl, ImVec2 lo, ImVec2 hi, bool hot)
        {
            const float u = std::max(1.0f, std::floor((hi.y - lo.y) / 24.0f)), mid = (lo.y + hi.y) * 0.5f;
            dl->AddRectFilled(ImVec2(lo.x + u, lo.y + u * 2), ImVec2(hi.x + u * 2, hi.y + u * 2), IM_COL32(0, 0, 0, 130));
            const ImU32 edge = hot ? IM_COL32(30, 116, 160, 255) : IM_COL32(12, 44, 66, 255), core = hot ? IM_COL32(56, 152, 194, 255) : IM_COL32(20, 68, 98, 255);
            Down(dl, lo, ImVec2(hi.x, mid), edge, core);
            Down(dl, ImVec2(lo.x, mid), hi, core, edge);
            dl->AddRect(lo, hi, hot ? kWhite : IM_COL32(150, 162, 170, 255), 0, 0, u);
        }
        static ImFont* TitleFont(float size)
        {
            return size < kOverlayFontPx * 0.8f && s_fontTitleSmall ? s_fontTitleSmall : s_fontTitle ? s_fontTitle : ImGui::GetFont();
        }
        static std::string Upper(const char* text)
        {
            std::string out(text);
            for (auto& c : out)
                if (c >= 'a' && c <= 'z')
                    c -= 32;
            return out;
        }
        static ImVec2 Measure(ImFont* font, float size, const char* text, float wrap = 0)
        {
            return font->CalcTextSizeA(size, FLT_MAX, wrap, text);
        }
        // Letter-spaced text; returns its width.
        static float Spaced(ImDrawList* dl, ImFont* font, float size, ImVec2 at, ImU32 col, const char* text, float gap)
        {
            float x = at.x;
            for (const char* p = text; *p; p++)
            {
                char ch[2] = { *p, 0 };
                dl->AddText(font, size, ImVec2(x, at.y), col, ch);
                x += Measure(font, size, ch).x + gap;
            }
            return x - at.x;
        }
        // Names as the game's own menus have them: soft humanist letters over a dark edge; titles
        // and lists of choices in capitals (Carved), options as written (Lettered). at.y is the
        // middle of the capitals. Returns the width; with no draw list it only measures. room:
        // the most it may take (smaller letters if it would take more).
        static float Carved(ImDrawList* dl, float size, ImVec2 at, ImU32 col, const char* text, float room = 0) { return Letters(dl, size, at, col, text, room, true); }
        static float Lettered(ImDrawList* dl, float size, ImVec2 at, ImU32 col, const char* text, float room = 0) { return Letters(dl, size, at, col, text, room, false); }
        static float Letters(ImDrawList* dl, float size, ImVec2 at, ImU32 col, const char* text, float room, bool capitals)
        {
            if (room > 0)
                if (const float w = Letters(nullptr, size, at, col, text, 0, capitals); w > room)
                    size *= room / w;
            ImFont* font = TitleFont(size);
            const std::string caps = capitals ? Upper(text) : std::string(text);
            const float gap = capitals ? size * 0.02f : 0.0f, up = font->Ascent / font->FontSize;
            at.y -= (up - 0.31f) * size;
            auto draw = [&](float x, float y, ImU32 c) {
                const float from = x;
                for (size_t i = 0; i < caps.size();)
                {
                    size_t n = 1;   // one letter, whole (UTF-8)
                    while (i + n < caps.size() && (uint8_t(caps[i + n]) & 0xC0) == 0x80)
                        n++;
                    const std::string ch = caps.substr(i, n);
                    if (dl)
                        dl->AddText(font, size, ImVec2(x, y), c, ch.c_str());
                    x += Measure(font, size, ch.c_str()).x + gap;
                    i += n;
                }
                return x - from - gap;
            };
            if (!dl)
                return draw(at.x, at.y, col);
            const float drop = std::max(1.0f, size * 0.05f);
            if (col != kBlack)   // (dark letters on the silver have no shadow)
                for (int i = 0; i < 4; i++)
                    draw(at.x + (i & 1 ? drop : -drop * 0.5f), at.y + (i & 2 ? drop : -drop * 0.5f), Fade(IM_COL32(0, 0, 0, 130), ((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f));
            return draw(at.x, at.y, col);
        }
        // The arrow at either side of the lit row's value.
        static void Chevron(ImDrawList* dl, ImVec2 c, float s, int dir, ImU32 col)
        {
            const ImVec2 a(c.x - dir * s * 0.35f, c.y - s), b(c.x + dir * s * 0.45f, c.y), d(c.x - dir * s * 0.35f, c.y + s);
            const ImVec2 p[3] = { a, b, d };
            dl->AddPolyline(p, 3, IM_COL32(0, 0, 0, 190), 0, s * 0.62f);
            dl->AddPolyline(p, 3, col, 0, s * 0.34f);
        }

        // ---- Option rows: the name up to the middle, the value after it; the chosen row is lit ----
        static inline ImVec2 s_rowAt;            // the next row's top left
        static inline float s_rowWidth = 0, s_valueX = 0, s_valueW = 0;
        static inline bool s_rowLit = false;
        static inline ImGuiID s_rowId = 0, s_rowFocus = 0, s_rowFocusNext = 0, s_rowFirst = 0;
        static inline bool s_rowSeen = false;   // an option was drawn this frame
        static inline const char* s_rowLabel = "";      // the option being drawn
        static inline std::string s_cursorOn;           // the option under the cursor, for the trace
        static inline const char* s_hint = nullptr;   // the lit row's help, for the hint bar

        static bool BeginRows(const char* id)
        {
            ImGui::PushID(id);
            s_rowAt = ImGui::GetCursorScreenPos();
            s_rowWidth = ImGui::GetContentRegionAvail().x;
            return true;
        }
        static void EndRows()
        {
            ImGui::SetCursorScreenPos(s_rowAt);
            ImGui::Dummy(ImVec2(1, 1));
            ImGui::PopID();
        }

        // A row: the label, then the control drawn at the cursor this leaves.
        static void Row(const char* label, const char* help = nullptr)
        {
            float em = ImGui::GetFontSize(), h = em * 1.9f, u = std::max(1.0f, em / 16.0f);
            ImVec2 lo = s_rowAt, hi(lo.x + s_rowWidth, lo.y + h);
            s_rowId = ImGui::GetID(label);
            s_rowLabel = label;
            // One lit row: the controller's, or the mouse's once the mouse moves.
            s_rowLit = ImGui::GetCurrentContext()->NavDisableMouseHover
                           ? s_rowFocus == s_rowId
                           : ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(lo, hi);
            if (s_rowLit && help)
                s_hint = help;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float split = lo.x + s_rowWidth * 0.47f;
            if (s_rowLit)
                Lit(dl, ImVec2(lo.x, lo.y + h * 0.05f), ImVec2(hi.x, hi.y - h * 0.05f));
            const float size = em * 1.16f, room = split - lo.x - em * 0.4f, w = std::min(Lettered(nullptr, size, lo, 0, label), room);
            Lettered(dl, size, ImVec2(split - w, (lo.y + hi.y) * 0.5f), s_rowLit ? kWhite : kBone, label, room);
            s_valueX = split + em * 0.35f;
            s_valueW = hi.x - s_valueX - em * 0.2f;
            ImGui::SetCursorScreenPos(ImVec2(s_valueX, lo.y + (h - ImGui::GetFrameHeight()) * 0.5f));
            s_rowAt.y = hi.y + u;
        }
        static void FocusItem()   // the controller's cursor to the item just drawn
        {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::GetCurrentContext()->NavDisableHighlight = false;
            ImGui::GetCurrentContext()->NavDisableMouseHover = true;
        }
        // After an item the controller can stop at; col > 0 is beside the one before.
        static void Stop(int col = 0)
        {
            if (col == 0)
                s_stopNow++;
            if (s_stopWant == s_stopNow && (col == 0 || col == s_colWant))
            {
                FocusItem();
                ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
            }
            if (ImGui::IsItemFocused())
                s_stopOn = s_stopNow, s_colOn = col, s_colsOn = col + 1;
            else if (s_stopOn == s_stopNow)
                s_colsOn = std::max(s_colsOn, col + 1);
        }
        static void RowItem()   // after a row's control: follow the controller's cursor
        {
            Stop();
            if (!s_rowSeen)
            {
                s_rowSeen = true;
                s_rowFirst = s_rowId;
                if (s_focusRow > 0)
                {
                    s_focusRow--;
                    FocusItem();
                }
            }
            if (ImGui::IsItemFocused())
            {
                s_rowFocusNext = s_rowId;
                s_cursorOn = s_rowLabel;
            }
        }
        static int RowStep() { return s_rowFocus == s_rowId ? s_rowStep : 0; }
        // lamp: -1 a list, 0 off, 1 on.
        static void RowValue(const char* text, bool dimmed = false, int lamp = -1)
        {
            float em = ImGui::GetFontSize();
            const float y = s_rowAt.y - em * 1.9f + em * 0.42f, arrow = em * 1.4f;
            const float room = s_valueW - arrow * 2;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 lo(s_valueX + arrow, y - em * 0.4f);
            const float w = Lettered(dl, em * 1.08f, ImVec2(lo.x, y + em * 0.53f), s_rowLit ? kWhite : kBone, text, room);
            (void)dimmed;
            // The arrows, on the lit row. On and Off have one, on the side the value can move to.
            if (s_rowLit && lamp != 0)
                Chevron(dl, ImVec2(s_valueX + arrow * 0.5f, y + em * 0.55f), em * 0.30f, -1, kIce);
            if (s_rowLit && lamp != 1)
                Chevron(dl, ImVec2(lamp >= 0 ? lo.x + w + arrow * 0.5f : s_valueX + s_valueW - arrow * 0.5f - em * 0.5f, y + em * 0.55f), em * 0.30f, 1, kIce);
        }

        static bool RowCheck(const char* label, bool* v, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            bool changed = ImGui::InvisibleButton("##v", ImVec2(s_valueW, ImGui::GetFrameHeight()));
            RowItem();
            changed |= RowStep() != 0;
            if (changed)
                *v = !*v;
            RowValue(*v ? "On" : "Off", !*v, *v ? 1 : 0);
            ImGui::PopID();
            return changed;
        }

        // The arrows step through the choices; the value itself opens the list.
        static bool RowCombo(const char* label, int* index, const char* const* items, int count, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            float arrow = ImGui::GetFontSize() * 1.4f, h = ImGui::GetFrameHeight();
            ImVec2 at = ImGui::GetCursorScreenPos();
            int pick = *index;
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::InvisibleButton("##prev", ImVec2(arrow, h)))
                pick = (pick + count - 1) % count;
            ImGui::SetCursorScreenPos(ImVec2(at.x + s_valueW - arrow, at.y));
            if (ImGui::InvisibleButton("##next", ImVec2(arrow, h)))
                pick = (pick + 1) % count;
            ImGui::PopItemFlag();
            ImGui::SetCursorScreenPos(ImVec2(at.x + arrow, at.y));
            ImGui::SetNextItemWidth(s_valueW - arrow * 2);
            for (int c : { ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_NavHighlight })
                ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
            bool open = ImGui::BeginCombo("##v", "", ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_HeightLarge);
            if (!open)
            {
                RowItem();
                if (int step = RowStep())
                    pick = (pick + count + step) % count;
            }
            else
            {
                s_rowFocusNext = s_rowId;
                s_stopOn = ++s_stopNow, s_colOn = 0, s_colsOn = 1;
            }
            ImGui::PopStyleColor(4);
            if (open)
            {
                for (int i = 0; i < count; i++)
                {
                    ImGui::PushID(i);
                    if (ImGui::Selectable(items[i], i == *index))
                        pick = i;
                    if (i == *index)
                        ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            bool changed = pick != *index;
            *index = pick;
            RowValue(items[std::clamp(pick, 0, count - 1)]);
            ImGui::PopID();
            return changed;
        }

        // The game's volume bar: white silver up to the value in a thin silver case, a knot at
        // either end, and the number at its right.
        static bool Slider(const char* id, int* v, int lo, int hi, const char* format = "%d")
        {
            float em = ImGui::GetFontSize(), side = em * 0.75f, w = s_valueW - em * 4.2f - side * 2;
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x + side, ImGui::GetCursorScreenPos().y));
            ImGui::SetNextItemWidth(w);
            for (int c : { ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_NavHighlight,
                           ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive })
                ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
            bool changed = ImGui::SliderInt(id, v, lo, hi, "", ImGuiSliderFlags_NoInput);
            ImGui::PopStyleColor(6);
            RowItem();
            if (int step = RowStep())
            {
                *v = std::clamp(*v + step * std::max(1, (hi - lo) / 100), lo, hi);
                changed = true;
            }
            // Where the (hidden) grab is: as SliderBehavior places it.
            ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            float inner = b.x - a.x - 4, grab = std::min(std::max(inner / (hi - lo + 1), ImGui::GetStyle().GrabMinSize), inner);
            float x0 = a.x + 2 + grab * 0.5f, x1 = b.x - 2 - grab * 0.5f, y = (a.y + b.y) * 0.5f;
            const float x = x0 + (x1 - x0) * float(*v - lo) / float(hi - lo), t = std::floor(em * 0.27f), u = Line(em);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ImVec2(x0 - u * 3, y - t - u * 3), ImVec2(x1 + u * 3, y + t + u * 3), IM_COL32(6, 10, 14, 255));
            dl->AddRect(ImVec2(x0 - u * 2, y - t - u * 2), ImVec2(x1 + u * 2, y + t + u * 2), s_rowLit ? kIce : IM_COL32(128, 156, 170, 255), 0, 0, u);
            Down(dl, ImVec2(x0, y - t), ImVec2(x1, y + t), IM_COL32(20, 24, 28, 255), IM_COL32(44, 50, 56, 255));
            Down(dl, ImVec2(x0, y - t), ImVec2(x, y + t), IM_COL32(246, 246, 244, 255), IM_COL32(190, 194, 198, 255));
            for (int side_ : { -1, 1 })
                Knot(dl, ImVec2((side_ < 0 ? x0 : x1) + side_ * em * 0.52f, y), em * 0.46f, side_ * 1.5707963f, s_rowLit ? kWhite : kSilver);
            char text[32];
            std::snprintf(text, sizeof(text), format, *v);
            float tw = ImGui::CalcTextSize(text).x;
            dl->AddText(ImVec2(s_valueX + s_valueW - em * 0.75f - tw, y - em * 0.5f), s_rowLit ? kWhite : kBone, text);
            return changed;
        }

        // quit: a fiery line under it (leaving the game).
        static bool CutButton(const char* label, bool quit = false)
        {
            const float em = ImGui::GetFontSize(), size = em * 0.98f, h = em * 1.6f, tw = Lettered(nullptr, size, ImVec2(0, 0), 0, label);
            const ImVec2 lo = ImGui::GetCursorScreenPos(), sz(tw + em * 1.8f, h), hi(lo.x + sz.x, lo.y + h);
            const bool pressed = ImGui::InvisibleButton(label, sz);
            const bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            Key(dl, lo, hi, hot);
            if (quit)
                dl->AddRectFilled(ImVec2(lo.x + 1, hi.y - em * 0.14f), ImVec2(hi.x - 1, hi.y - 1), kFire);
            Lettered(dl, size, ImVec2(lo.x + (sz.x - tw) * 0.5f, (lo.y + hi.y) * 0.5f), hot ? kWhite : kBone, label);
            return pressed;
        }
        static bool RowButton(const char* label, const char* button, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            bool pressed = CutButton(button);
            RowItem();
            ImGui::PopID();
            return pressed;
        }

        static void Note(const char* text)
        {
            float em = ImGui::GetFontSize();
            ImGui::SetCursorScreenPos(ImVec2(s_rowAt.x + em * 0.4f, s_rowAt.y + em * 0.25f));
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(ImVec4(0.98f, 0.66f, 0.30f, 1.0f), "%s", text);   // firelight: needs attention
            ImGui::PopTextWrapPos();
            s_rowAt.y = ImGui::GetItemRectMax().y + em * 0.35f;
        }

        // A pop-up's frame: the panel's lines and knots.
        static void Brackets()
        {
            const ImVec2 a = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float em = ImGui::GetFontSize();
            dl->PushClipRectFullScreen();
            Frame(dl, ImVec2(a.x, a.y), ImVec2(a.x + s.x, a.y + s.y), em, em * 0.62f);
            dl->PopClipRect();
        }

        // A pop-up's page.
        static void Page(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float em)
        {
            Down(dl, lo, hi, IM_COL32(24, 20, 15, 250), IM_COL32(9, 8, 6, 250));
        }
        // Its name, on a blue plate on a silver band.
        static void Title(ImDrawList* dl, ImVec2 lo, ImVec2 hi, float em, const char* text)
        {
            const float y = Band(dl, lo, ImVec2(hi.x, lo.y + em * 2.7f), em), half = em * 0.62f, mid = (lo.x + hi.x) * 0.5f;
            const float most = (hi.x - lo.x) * 0.5f - half * 8.0f, w = Carved(nullptr, em * 1.12f, lo, 0, text);
            const float halfW = std::clamp(w * 0.5f + em * 2.0f, em * 5.0f, most), room = halfW * 2 - em * 2.4f;
            Plate(dl, mid, y, halfW, half, em);
            Carved(dl, em * 1.12f, ImVec2(mid - std::min(w, room) * 0.5f, y), kWhite, text, room);
        }

        static std::string Utf8(const std::u16string& s)
        {
            std::string o;
            for (char16_t c : s)
            {
                char b[5] = {};
                ImTextCharToUtf8(b, c);
                o += b;
            }
            return o;
        }

        // The console's message box (XamShowMessageBoxUI): the game's own words and buttons.
        // Up / down (or left / right) and A, the arrow keys and Enter, or the mouse; B or Esc
        // backs out.
        static void DrawMessageBox(ImGuiIO& io, float scale, const vbfa::textentry::Request& r)
        {
            static uint32_t s_serial = 0;
            static int s_lit = 0;
            const int count = int(r.buttons.size());
            int step = 0, chosen = -2;   // -2 = not yet, -1 = backed out
            if (s_serial != r.serial)
            {
                s_serial = r.serial;
                s_lit = std::clamp(r.focus, 0, count - 1);
                s_entryArmed = false;   // the press that opened it doesn't answer it
                s_entryPressed = 0;
                io.InputQueueCharacters.resize(0);
                vbfa::renderer_host::Log("Message box on screen");
            }
            else
            {
                for (int key : { ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadDpadRight, ImGuiKey_DownArrow, ImGuiKey_RightArrow })
                    step += ImGui::IsKeyPressed(ImGuiKey(key), false);
                for (int key : { ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadLeft, ImGuiKey_UpArrow, ImGuiKey_LeftArrow })
                    step -= ImGui::IsKeyPressed(ImGuiKey(key), false);
                s_lit = std::clamp(s_lit + step, 0, count - 1);
                for (ImWchar c : io.InputQueueCharacters)
                    chosen = c == 13 ? s_lit : c == 27 ? -1 : chosen;
                if (s_entryPressed & 0x1010) chosen = s_lit;   // A or Start
                if (s_entryPressed & 0x2000) chosen = -1;      // B
            }

            ImGuiStyle saved = ImGui::GetStyle();
            ApplyStyle(scale);
            ImGui::GetStyle().WindowBorderSize = 0;
            const float em = ImGui::GetFontSize(), pad = em * 1.5f, width = em * 30, row = em * 2.2f;
            const std::string title = Utf8(r.title), text = Utf8(r.description);
            const float textH = Measure(ImGui::GetFont(), em, text.c_str(), width - pad * 2).y;
            const ImVec2 size(width, em * 2.9f + pad + textH + pad + count * row + pad * 0.5f);
            ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - size.x) * 0.5f, (io.DisplaySize.y - size.y) * 0.5f));
            ImGui::SetNextWindowSize(size);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("##messagebox", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            ImGui::PopStyleVar();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 wp = ImGui::GetWindowPos(), we(wp.x + size.x, wp.y + size.y);
            Page(dl, wp, we, em);
            Brackets();
            Title(dl, wp, we, em, title.empty() ? "Viking: Battle for Asgard" : title.c_str());
            dl->AddText(ImGui::GetFont(), em, ImVec2(wp.x + pad, wp.y + em * 2.9f + pad), kWhite, text.c_str(), nullptr, width - pad * 2);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);   // the lit button is kept here, not by ImGui
            for (int i = 0; i < count; i++)
            {
                const ImVec2 lo(wp.x + pad, wp.y + em * 2.9f + pad * 2 + textH + i * row), hi(we.x - pad, lo.y + row - em * 0.35f);
                ImGui::SetCursorScreenPos(lo);
                ImGui::PushID(i);
                if (ImGui::InvisibleButton("##button", ImVec2(hi.x - lo.x, hi.y - lo.y)))
                    chosen = i;
                if (ImGui::IsItemHovered() && (io.MouseDelta.x || io.MouseDelta.y))
                    s_lit = i;
                ImGui::PopID();
                const bool lit = i == s_lit;
                if (lit)
                    Lit(dl, lo, hi);
                const std::string name = Utf8(r.buttons[i]);
                const float nw = Lettered(nullptr, em * 1.08f, lo, 0, name.c_str());
                Lettered(dl, em * 1.08f, ImVec2((lo.x + hi.x - nw) * 0.5f, (lo.y + hi.y) * 0.5f), lit ? kWhite : kBone, name.c_str());
            }
            ImGui::PopItemFlag();
            ImGui::End();
            ImGui::GetStyle() = saved;
            if (chosen > -2)
                vbfa::textentry::Choose(r.id, chosen);
        }

        // The console's keyboard (XamShowKeyboardUI), in the F1 menu's style: typed on a
        // real keyboard, or picked with a controller or the mouse.
        static void DrawTextEntry(ImGuiIO& io, float scale)
        {
            static uint32_t s_serial = 0;
            static std::u16string s_text;
            static bool s_shift = false;
            vbfa::textentry::Request r;
            if (!vbfa::textentry::Current(r))
                return;
            if (s_serial != r.serial)
            {
                s_serial = r.serial;
                s_entryArmed = false;
                s_text = r.text.substr(0, r.maxLength);
                s_shift = s_text.empty();
                s_focusRow = 3;
                s_entryPressed = 0;
                io.InputQueueCharacters.resize(0);
            }
            auto add = [&](char16_t c) {
                if (s_text.size() < r.maxLength)
                    s_text += c;
                if (s_shift && c != u' ')
                    s_shift = false;
            };
            auto erase = [&] { if (!s_text.empty()) s_text.pop_back(); };
            int finish = 0;   // 1 done, -1 cancelled
            for (ImWchar c : io.InputQueueCharacters)
            {
                if (c == 8) erase();
                else if (c == 13) finish = 1;
                else if (c == 27) finish = -1;
                else if (c >= 32 && c != 127) add(char16_t(c));
            }
            if (s_entryPressed & 0x4000) erase();          // X
            if (s_entryPressed & 0x8000) add(u' ');        // Y
            if (s_entryPressed & 0x0300) s_shift = !s_shift;   // LB / RB
            if (s_entryPressed & 0x0010) finish = 1;       // Start
            if (s_entryPressed & 0x2000) finish = -1;      // B

            ImGuiStyle saved = ImGui::GetStyle();
            ApplyStyle(scale);
            ImGui::GetStyle().WindowBorderSize = 0;
            const float em = ImGui::GetFontSize();
            const ImVec2 size(em * 33, em * 21.5f);
            ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - size.x) * 0.5f, (io.DisplaySize.y - size.y) * 0.5f));
            ImGui::SetNextWindowSize(size);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("##textentry", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            ImGui::PopStyleVar();
            Brackets();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 wp = ImGui::GetWindowPos(), we(wp.x + size.x, wp.y + size.y);
            Page(dl, wp, we, em);
            const std::string title = Utf8(r.title);
            Title(dl, wp, we, em, title.empty() ? "Enter text" : title.c_str());
            std::string description = Utf8(r.description);
            dl->AddText(ImGui::GetFont(), em * 0.95f, ImVec2(wp.x + em * 1.5f, wp.y + em * 3.5f), kSilver, description.c_str(), nullptr, em * 30);
            // What has been typed, and how much fits.
            ImVec2 a(wp.x + em * 1.5f, wp.y + em * 5.9f), b(we.x - em * 1.5f, wp.y + em * 8.0f);
            dl->AddRectFilled(a, b, IM_COL32(4, 4, 5, 255));
            dl->AddRect(a, b, kSilverDim, 0, 0, Line(em));
            std::string text = Utf8(s_text);
            dl->PushClipRect(a, b, true);
            float tw = Measure(ImGui::GetFont(), em * 1.25f, text.c_str()).x, room = b.x - a.x - em * 5;
            float tx = a.x + em * 0.6f - std::max(0.0f, tw - room);
            dl->AddText(ImGui::GetFont(), em * 1.25f, ImVec2(tx, a.y + em * 0.35f), kWhite, text.c_str());
            if (std::fmod(ImGui::GetTime(), 1.0) < 0.6)
                dl->AddRectFilled(ImVec2(tx + tw + em * 0.1f, a.y + em * 0.4f), ImVec2(tx + tw + em * 0.2f, b.y - em * 0.4f), kIce);
            dl->PopClipRect();
            char count[32];
            std::snprintf(count, sizeof(count), "%zu / %u", s_text.size(), r.maxLength);
            dl->AddText(ImGui::GetFont(), em * 0.85f, ImVec2(b.x - Measure(ImGui::GetFont(), em * 0.85f, count).x - em * 0.5f, a.y + em * 0.6f), kSilver, count);

            static const char* kRows[2][4] = { { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm,.'" },
                                               { "!@#$%&*()?", "QWERTYUIOP", "ASDFGHJKL_", "ZXCVBNM:;/" } };
            const float kw = (b.x - a.x - em * 0.35f * 9) / 10, kh = em * 1.75f;
            for (int row = 0; row < 4; row++)
                for (int col = 0; col < 10; col++)
                {
                    char key[2] = { kRows[s_shift][row][col], 0 };
                    ImGui::SetCursorScreenPos(ImVec2(a.x + col * (kw + em * 0.35f), b.y + em * 0.8f + row * (kh + em * 0.35f)));
                    ImGui::PushID(row * 10 + col);
                    ImVec2 lo = ImGui::GetCursorScreenPos(), hi(lo.x + kw, lo.y + kh);
                    bool hit = ImGui::InvisibleButton("key", ImVec2(kw, kh));
                    if (s_focusRow > 0 && row == 1 && col == 0)
                    {
                        s_focusRow--;
                        FocusItem();
                    }
                    bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && io.NavVisible);
                    Key(dl, lo, hi, hot);
                    ImVec2 ks = Measure(TitleFont(em * 1.1f), em * 1.1f, key);
                    dl->AddText(TitleFont(em * 1.1f), em * 1.1f, ImVec2((lo.x + hi.x - ks.x) * 0.5f, (lo.y + hi.y - ks.y) * 0.5f), kWhite, key);
                    if (hit)
                        add(char16_t(key[0]));
                    ImGui::PopID();
                }
            ImGui::SetCursorScreenPos(ImVec2(a.x, b.y + em * 9.45f));
            if (CutButton("Shift")) s_shift = !s_shift;
            ImGui::SameLine(0, em * 0.5f);
            if (CutButton("Space")) add(u' ');
            ImGui::SameLine(0, em * 0.5f);
            if (CutButton("Delete")) erase();
            ImGui::SameLine(0, em * 0.5f);
            if (CutButton("Done")) finish = 1;
            ImGui::SameLine(0, em * 0.5f);
            if (CutButton("Cancel", true)) finish = -1;
            bool pad = false, ps = vbfa::options::ButtonPrompts() == 2;
            for (auto& name : vbfa::ConnectedControllers())
                if (!name.empty())
                {
                    pad = true;
                    if (vbfa::options::ButtonPrompts() == 0 && (name.find("PS") != std::string::npos || name.find("Dual") != std::string::npos))
                        ps = true;
                }
            if (vbfa::options::ButtonPrompts() == 0 && vbfa::KeyboardInUse())
                pad = false;
            const char* hint = !pad ? "Type, then Enter for done or Esc to cancel"
                               : ps ? "Square Delete    Triangle Space    L1 Shift    Options Done    Circle Cancel"
                                    : "X Delete    Y Space    LB Shift    Start Done    B Cancel";
            dl->AddText(ImGui::GetFont(), em * 0.85f, ImVec2(a.x, we.y - em * 1.5f), kSilver, hint);
            ImGui::End();
            ImGui::GetStyle() = saved;
            if (finish)
                vbfa::textentry::Finish(r.id, finish > 0, s_text);
        }

#if GAME_FR
        // Jet's look (outfit.cpp): his armour's panels and plates, his skin.
        void TabCharacter()
        {
            ImGui::TextDisabled("Jet Brody's look - changes straight away.");
            ImGui::Spacing();
            if (!BeginRows("character"))
                return;
            {
                static const char* kColours[] = { "Original", "Red", "Blue", "Black", "White", "Green", "Purple", "Pink", "Fire" };
                int suit = vbfa::options::OutfitColour();
                if (RowCombo("Suit colour", &suit, kColours, 9, "Recolours the red panels on Jet's armour."))
                {
                    vbfa::options::SetOutfitColour(suit);
                    vbfa::renderer::RecheckTextures();
                }
                static const char* kShades[] = { "Original", "Darker", "Lighter" };
                int shade = std::min(vbfa::options::HairColour(), 2);
                if (RowCombo("Plate shade", &shade, kShades, 3, "Darkens or lightens the grey plates of Jet's armour."))
                {
                    vbfa::options::SetHairColour(shade);
                    vbfa::renderer::RecheckTextures();
                }
                static const char* kSkin[] = { "Original", "Pale", "Tan", "Brown", "Dark", "Alien green", "Alien blue",
                                               "Alien grey", "Alien purple", "Alien red", "Gold", "Inferno" };
                int skin = vbfa::options::SkinColour();
                if (RowCombo("Skin colour", &skin, kSkin, 12, "Jet's skin tone (face and head). Inferno: charred, glowing like embers - pairs with the Fire suit."))
                {
                    vbfa::options::SetSkinColour(skin);
                    vbfa::renderer::RecheckTextures();
                }
            }
            EndRows();
        }
#endif

        void TabGeneral()
        {
            if (!BeginRows("general"))
                return;
            {
                static const int kIds[] = { 0, 1, 3, 4, 5, 6 };
                static const char* kNames[] = { "Automatic (Windows)", "English", "Deutsch", "Fran\xC3\xA7" "ais",
                                                "Espa\xC3\xB1" "ol", "Italiano" };
                int setting = vbfa::options::LanguageSetting(), pick = 0;
                for (int i = 0; i < 6; i++)
                    if (kIds[i] == setting)
                        pick = i;
                if (RowCombo("Language", &pick, kNames, 6, "Text in the menus and subtitles. Takes effect at the next start."))
                    vbfa::options::SetLanguage(kIds[pick]);
            }
#if GAME_DWG3
            {
                static const char* kNames[] = { "As set in the game", "English", "Japanese" };   // as the launcher
                int pick = vbfa::options::Voices();
                if (RowCombo("Voices", &pick, kNames, 3, "Missions and movies. Changes from the next line spoken; a movie that is playing keeps its own."))
                    vbfa::options::SetVoices(pick);
            }
#endif
#if !GAME_FNC
            {
                static const char* kNames[] = { "Automatic", "A B X Y", "PlayStation", "Keyboard / mouse" };
                int pick = vbfa::options::ButtonPrompts();
                if (RowCombo("Button prompts", &pick, kNames, 4,
#if GAME_FR || GAME_LP2 || GAME_QT || GAME_VBFA
                             "Automatic: whatever you used last. Keyboard and mouse keys, PlayStation symbols for a "
                             "PlayStation controller, A B X Y for any other. Changes straight away."))
#else
                             "Automatic: keyboard and mouse with no controller connected at startup, PlayStation "
                             "symbols with a PlayStation controller, A B X Y otherwise. Takes effect at the next start."))
#endif
                    vbfa::options::SetButtonPrompts(pick);
            }
#endif
            bool showFps = vbfa::options::ShowFps();
            if (RowCheck("FPS counter", &showFps, "Shows the frame rate while you play."))
                vbfa::options::SetShowFps(showFps);
#if GAME_WET
            EndRows();
            TabMusic();
            if (!BeginRows("general2"))
                return;
#endif
            bool skip = vbfa::options::SkipIntro();
            if (RowCheck("Skip intro movies", &skip, "Straight to the title screen at startup (no logo and legal movies)."))
                vbfa::options::SetSkipIntro(skip);
            bool backups = vbfa::options::SaveBackups();
            if (RowCheck("Back up saves at start", &backups,
                         "Each start copies the saves and achievements to game\\hdd\\save-backups; the last 10 are kept."))
                vbfa::options::SetSaveBackups(backups);
            EndRows();
        }

        // Your music (music.cpp), in the General tab.
        void TabMusic()
        {
            ImGui::Spacing();
            ImGui::TextDisabled("Your music");
            if (!BeginRows("music"))
                return;
            static const char* kModes[] = { "Off (the game's music)", "When the game plays music", "All the time" };
            int mode = vbfa::options::MusicMode();
            if (RowCombo("Play your songs", &mode, kModes, 3,
                         "Songs from your music folder instead of the game's: a new one each time the game's music "
                         "starts (fading out when it stops), or one after another all the time. Turn the game's own "
                         "music volume down in its Options menu."))
            {
                vbfa::options::SetMusicMode(mode);
                if (mode)
                    vbfa::music::Start();
            }
            if (mode)
            {
                int volume = vbfa::options::MusicVolume(), pick = volume;
                Row("Volume");
                Slider("##musicvol", &pick, 0, 100, "%d%%");
                if (pick != volume)
                    vbfa::options::SetMusicVolume(pick);
                bool shuffle = vbfa::options::MusicShuffle();
                if (RowCheck("Shuffle", &shuffle))
                {
                    vbfa::options::SetMusicShuffle(shuffle);
                    vbfa::music::Rescan();
                }
                auto st = vbfa::music::GetStatus();
                Row("Now playing", "Media keys work too: next, previous, play / pause.");
                if (st.tracks == 0)
                    ImGui::TextDisabled("No songs yet - add MP3, M4A, FLAC, WAV or WMA files to the folder");
                else
                    ImGui::TextUnformatted(st.playing ? (st.paused ? ("(paused) " + st.title).c_str() : st.title.c_str())
                                                      : "(waiting for the game's music)");
                Row("");
                if (ImGui::Button("Previous"))
                    vbfa::music::Previous();
                ImGui::SameLine();
                if (ImGui::Button(st.paused ? "Play" : "Pause"))
                    vbfa::music::TogglePause();
                ImGui::SameLine();
                if (ImGui::Button("Next"))
                    vbfa::music::Next();
                Row("Folder", "Change it in the launcher or vbfa.ini music_folder.");
                ImGui::TextDisabled("%s (%d songs)", st.folder.c_str(), st.tracks);
                Row("");
                if (ImGui::Button("Open the folder"))
                {
#if XE_PLATFORM_WIN32
                    std::error_code ec;
                    std::filesystem::path folder = std::filesystem::u8path(st.folder);
                    std::filesystem::create_directories(folder, ec);
                    ShellExecuteW(nullptr, L"open", folder.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
                }
                ImGui::SameLine();
                if (ImGui::Button("Look for new songs"))
                    vbfa::music::Rescan();
            }
            EndRows();
        }

        void TabDisplay()
        {
            if (!BeginRows("display"))
                return;
            bool fullscreen = s_window && s_window->window && s_window->window->IsFullscreen();
            if (RowCheck("Fullscreen", &fullscreen, "Also F11."))
            {
                // Not while painting: switching resizes the swap chain the
                // presenter is drawing into (that crashed in the driver).
                s_window->app->CallInUIThreadDeferred([fullscreen] { s_window->window->SetFullscreen(fullscreen); });
                vbfa::options::SetFullscreen(fullscreen);
            }
            {
                static const char* kNames[] = { "720p (original)", "1440p", "2160p (4K)" };
                int pick = vbfa::options::ResolutionScale() - 1;
                if (RowCombo("Resolution", &pick, kNames, 3, "The game renders at this resolution; takes effect at the next start."))
                    vbfa::options::SetResolutionScale(pick + 1);
                if (vbfa::options::ResolutionScale() != vbfa::options::RunningResolutionScale())
                    Note("Restart the game to change the resolution.");
            }
#if GAME_DS || GAME_FR
            {
                bool wide = vbfa::options::Widescreen();
                if (RowCheck("Widescreen / ultrawide", &wide, "Fills 21:9 and 32:9 screens with a wider view in play. Sharpest after a restart."))
                    vbfa::options::SetWidescreen(wide);
                if (wide)
                {
                    bool hud = vbfa::options::WidescreenHud();
                    if (RowCheck("HUD in the middle", &hud, "Keeps the HUD and menus 16:9 in the middle of a wider screen."))
                        vbfa::options::SetWidescreenHud(hud);
                }
            }
#endif
#if GAME_WET
            bool wide = vbfa::options::Widescreen();
            if (RowCheck("Widescreen / ultrawide", &wide, "Fills 21:9 and 32:9 screens with a wider view. Sharpest after a restart."))
                vbfa::options::SetWidescreen(wide);
            if (wide)
            {
                bool hud = vbfa::options::WidescreenHud();
                if (RowCheck("HUD in the middle", &hud, "Keeps the HUD and menus 16:9 in the middle of a wider screen."))
                    vbfa::options::SetWidescreenHud(hud);
            }
            {
                int fov = vbfa::options::Fov(), pick = fov;
                Row("Field of view", "Horizontal, at 16:9. 90 is the game's own.");
                Slider("##fov", &pick, 60, 130, "%d\xC2\xB0");
                if (pick != fov)
                    vbfa::options::SetFov(pick);
            }
#endif
#if GAME_DS || GAME_FR || GAME_JWSH || GAME_LP2 || GAME_DWG3 || GAME_QT || GAME_VBFA
            {
                int fov = vbfa::options::CameraFov(), pick = fov;
#if GAME_DWG3
                Row("Field of view", "Horizontal, in degrees at 16:9 (wider screens see more at the sides). 59 is the game's own.");
#elif GAME_VBFA
                Row("Field of view", "Horizontal, in degrees at 16:9. 86 is the game's own. Higher shows more around you.");
#elif GAME_QT
                Row("Field of view", "Horizontal, in degrees at 16:9. 81 is the game's own; aiming still zooms in, and cutscenes keep their framing.");
#elif GAME_LP2
                Row("Field of view", "Horizontal, in degrees at 16:9. 73 is the game's own; aiming still zooms in, and cutscenes keep their framing.");
#elif GAME_JWSH
                Row("Field of view", "Horizontal, in degrees. 90 is the game's own; aiming still zooms in from it.");
#elif GAME_FR
                Row("Field of view", "Horizontal, in degrees at 16:9 (wider screens see more at the sides). 52 is the game's own.");
#else
                Row("Field of view", "The game's camera field of view. 65 is the game's own.");
#endif
                Slider("##camfov", &pick, vbfa::options::kMinCameraFov, vbfa::options::kMaxCameraFov, "%d\xC2\xB0");
                if (pick != fov)
                    vbfa::options::SetCameraFov(pick);
            }
#endif
#if GAME_QT
            {
                int aim = vbfa::options::AimView(), pick = aim;
                Row("View while aiming", "100% is the game's own zoom. Higher zooms in less when you hold aim; scopes keep their zoom.");
                Slider("##aimview", &pick, vbfa::options::kMinAimView, vbfa::options::kMaxAimView, "%d%%");
                if (pick != aim)
                    vbfa::options::SetAimView(pick);
            }
            {
                int size = vbfa::options::CrosshairSize(), pick = size;
                Row("Crosshair size", "100% is the game's own.");
                Slider("##crosshair", &pick, vbfa::options::kMinCrosshair, vbfa::options::kMaxCrosshair, "%d%%");
                if (pick != size)
                    vbfa::options::SetCrosshairSize(pick);
            }
#endif

#if GAME_DWG3
            bool hdMap = vbfa::options::HdMap();
            if (RowCheck("HD map", &hdMap, "The mission map and its icons redrawn in high resolution."))
            {
                vbfa::options::SetHdMap(hdMap);
                vbfa::renderer::RecheckTextures();
            }
#endif
            bool vsync = vbfa::options::Vsync();
            if (RowCheck("V-Sync", &vsync, "No tearing. Turn off for G-Sync / FreeSync."))
                vbfa::options::SetVsync(vsync);
            EndRows();
        }

#if GAME_DS
        // Fracture's own settings (ds_cvars.cpp), applied at startup.
        void TabGame()
        {
            if (!BeginRows("game"))
                return;
            bool fx30 = vbfa::options::Effects30();
            if (RowCheck("Effects at 30 FPS", &fx30,
                         "Above 30 FPS: sparks and other particle effects (the glaive hitting walls) update 30 times a second, "
                         "as the game was made for. Off: every frame (can flash on screen at high frame rates)."))
                vbfa::options::SetEffects30(fx30);
            for (int i = 0; i < vbfa::gamesettings::SwitchCount(); i++)
            {
                bool on = vbfa::gamesettings::SwitchOn(i);
                if (RowCheck(vbfa::gamesettings::SwitchLabel(i), &on, vbfa::gamesettings::SwitchHelp(i)))
                    vbfa::gamesettings::SetSwitch(i, on);
            }
            if (vbfa::gamesettings::SwitchesNeedRestart())
                Note("Restart the game to apply these changes.");
            EndRows();
        }
#endif

        void TabGraphics()
        {
            if (!BeginRows("graphics"))
                return;
            int aa = vbfa::options::Antialiasing(), aaPick = aa;
            int filter = vbfa::options::Filter(), filterPick = filter;
            int sharp = vbfa::options::Sharpness(), sharpPick = sharp;
            {
                static const char* kNames[] = { "Off", "FXAA", "FXAA (extreme)", "SMAA (sharper)" };
                RowCombo("Anti-aliasing", &aaPick, kNames, 4, "Smooths jagged edges. SMAA keeps the picture sharpest.");
            }
            {
                static const char* kNames[] = { "Bilinear", "AMD CAS (sharpen)", "AMD FSR (upscale)", "NVIDIA NIS (upscale)" };
                RowCombo("Scaling", &filterPick, kNames, 4, "How the image is scaled to the window or screen.");
            }
            if (filterPick == 3)
            {
                Row("NIS sharpness");
                Slider("##nis", &sharpPick, 0, 100, "%d%%");
                if (s_nisUnsupported)
                    Note("NIS needs the Direct3D 12 renderer; AMD FSR is used instead.");
            }
            if (aaPick != aa || filterPick != filter || sharpPick != sharp)
            {
                vbfa::options::SetAntialiasing(aaPick);
                vbfa::options::SetFilter(filterPick);
                vbfa::options::SetSharpness(sharpPick);
                ApplyPostProcessing();
            }
            {
                int b = vbfa::options::Brightness(), c = vbfa::options::Contrast(), g = vbfa::options::Gamma(),
                    sat = vbfa::options::Saturation();
                int nb = b, nc = c, ng = g, ns = sat;
                Row("Brightness", "0 is the game's own.");
                Slider("##brightness", &nb, -50, 50, "%d");
                Row("Contrast", "100% is the game's own.");
                Slider("##contrast", &nc, 50, 150, "%d%%");
                Row("Gamma", "100% is the game's own.");
                Slider("##gamma", &ng, 50, 150, "%d%%");
                Row("Colour", "100% is the game's own. 0% is black and white.");
                Slider("##saturation", &ns, 0, 200, "%d%%");
                if (nb != b || nc != c || ng != g || ns != sat)
                {
                    vbfa::options::SetColour(nb, nc, ng, ns);
                    ApplyPostProcessing();
                }
                int sf = vbfa::options::ScreenFilter(), sfs = vbfa::options::ScreenFilterStrength();
                int nsf = sf, nsfs = sfs;
                // Ids as in vbfa_colour.h.
                static const int kFilterIds[] = { 0, 1, 2, 3, 5, 9 };
                static const char* kFilters[] = { "Off", "Film Grit (film grain)", "Cold Front (drained, red kept)",
                                                  "Comic Ink", "Arcade (CRT)", "Vivid (rich colour)" };
                int pickIndex = 0;
                for (int i = 0; i < 6; i++)
                    if (kFilterIds[i] == sf)
                        pickIndex = i;
                if (RowCombo("Screen filter", &pickIndex, kFilters, 6, "A look laid over the final picture. The menus here are not affected."))
                    nsf = kFilterIds[std::clamp(pickIndex, 0, 5)];
                if (nsf != 0)
                {
                    Row("Filter strength");
                    Slider("##filterstrength", &nsfs, 0, 100, "%d%%");
                }
                if (nsf != sf || nsfs != sfs)
                {
                    vbfa::options::SetScreenFilter(nsf, nsfs);
                    ApplyPostProcessing();
                }
                if (nb != 0 || nc != 100 || ng != 100 || ns != 100)
                {
                    if (RowButton("Picture", "Reset", "Brightness, contrast, gamma and colour back to the game's own."))
                    {
                        vbfa::options::SetColour(0, 100, 100, 100);
                        ApplyPostProcessing();
                    }
                }
            }
#if GAME_WET
            {
                int grain = vbfa::options::FilmGrain(), pick = grain;
                Row("Film grain");
                Slider("##grain", &pick, 0, 100, "%d%%");
                if (pick != grain)
                {
                    vbfa::options::SetFilmGrain(pick);
                    ApplyPostProcessing();
                }
            }
            {
                int outfit = vbfa::options::OutfitColour();
                static const char* kOutfits[] = { "Original", "Red", "Blue", "Black", "White", "Green", "Purple", "Pink" };
                if (RowCombo("Rubi's outfit", &outfit, kOutfits, 8, "Recolours her top and leather trousers (her skin, tattoos and hair stay as they are)."))
                {
                    vbfa::options::SetOutfitColour(outfit);
                    vbfa::renderer::RecheckTextures();
                }
                int hair = vbfa::options::HairColour();
                static const char* kHair[] = { "Original", "Blonde", "Platinum", "Red", "Pink", "Blue", "Purple", "Green", "Brown" };
                if (RowCombo("Rubi's hair", &hair, kHair, 9, "Recolours her hair."))
                {
                    vbfa::options::SetHairColour(hair);
                    vbfa::renderer::RecheckTextures();
                }
            }
#endif
            bool aniso = vbfa::options::AnisotropicFiltering();
            if (RowCheck("16x texture filtering", &aniso, "Sharper floors and walls seen at an angle; costs very little."))
            {
                vbfa::options::SetAnisotropicFiltering(aniso);
                ApplyPostProcessing();
            }
#if GAME_WET
            bool blur = vbfa::options::MotionBlur(), dof = vbfa::options::DepthOfField(), shake = vbfa::options::CameraShake();
            if (RowCheck("Motion blur", &blur, "Off is also a little faster on slower graphics cards."))
                vbfa::options::SetMotionBlur(blur);
            if (RowCheck("Depth of field", &dof, "Off is also a little faster on slower graphics cards."))
                vbfa::options::SetDepthOfField(dof);
            if (RowCheck("Camera shake", &shake, "Including the shaky film effect that goes with it."))
                vbfa::options::SetCameraShake(shake);
            bool borders = vbfa::options::HideBorders();
            if (RowCheck("Hide screen-edge frame", &borders, "The dark vignette / cinematic frame at the edges of the screen."))
                vbfa::options::SetHideBorders(borders);
#endif
            EndRows();
        }

        void TabPerformance()
        {
            if (!BeginRows("performance"))
                return;
#if GAME_DWG3
            {
                // (qt_fps.cpp)
                static const char* names[] = { "30", "40 (handheld)", "60 (the game's own)" };
                static const int rates[] = { 30, 40, 60 };
                int now = vbfa::options::ConfiguredFps(), index = now <= 30 ? 0 : now <= 40 ? 1 : 2;
                if (RowCombo("Frame rate", &index, names, 3, "Missions and menus alike; the game keeps its right speed at any of them."))
                    vbfa::options::SetFps(rates[index]);
                if (vbfa::options::UnevenPacing())
                {
                    char text[120];
                    std::snprintf(text, sizeof(text), "%d FPS doesn't divide into this %d Hz screen: with V-Sync on it won't be perfectly smooth.",
                                  vbfa::options::Fps(), vbfa::options::MonitorRefreshRate());
                    Note(text);
                }
            }
#else
            {
                // Choices, then "Custom" with a slider for any other rate.
                static const int kRates[] = { 30, 40, 60, 120, 144, 165, 240, 360 };
                int fps = vbfa::options::ConfiguredFps();
                char monitor[40];
                std::snprintf(monitor, sizeof(monitor), "Match monitor (%d Hz)", vbfa::options::MonitorRefreshRate());
                const char* names[] = { monitor, "30 (original)", "40 (handheld)", "60", "120", "144", "165", "240", "360", "Custom" };
                static bool custom = false;
                int index = 9;
                if (fps == 0)
                    index = 0;
                for (int i = 0; i < 8; i++)
                    if (fps == kRates[i])
                        index = i + 1;
                if (custom)
                    index = 9;
                if (RowCombo("Frame rate", &index, names, 10, "30 is the game's own. The game keeps its right speed at any of them."))
                {
                    custom = index == 9;
                    if (index == 0)
                        vbfa::options::SetFps(0);
                    else if (index <= 8)
                        vbfa::options::SetFps(kRates[index - 1]);
                }
                if (index == 9)
                {
                    int rate = fps ? fps : vbfa::options::MonitorRefreshRate(), pick = rate;
                    Row("Custom rate");
                    Slider("##rate", &pick, 30, 360, "%d FPS");
                    if (pick != rate)
                        vbfa::options::SetFps(pick);
                }
                int running = vbfa::options::Fps(), wanted = fps ? fps : vbfa::options::MonitorRefreshRate();
                if (running != wanted)
                {
                    char text[80];
                    std::snprintf(text, sizeof(text), "A video or cutscene is playing: %d FPS until it ends.", running);
                    Note(text);
                }
                else if (vbfa::options::UnevenPacing())
                {
                    char text[120];
                    std::snprintf(text, sizeof(text), "%d FPS doesn't divide into this %d Hz screen: with V-Sync on it won't be perfectly smooth.",
                                  running, vbfa::options::MonitorRefreshRate());
                    Note(text);
                }
            }
#endif
#if !GAME_JWSH && !GAME_DWG3
            bool videoMode = vbfa::options::VideoMode();
            if (RowCheck("Videos at 30 FPS", &videoMode, "Avoids flicker in the game's videos."))
                vbfa::options::SetVideoMode(videoMode);
#endif
#if GAME_WET
            bool cutsceneFps = vbfa::options::CutsceneFps30();
            if (RowCheck("Cutscenes at 30 FPS", &cutsceneFps, "In-game cutscenes as on the console, which keeps speech in sync."))
                vbfa::options::SetCutsceneFps30(cutsceneFps);
#endif
            bool asyncShaders = vbfa::options::AsyncShaders();
            if (RowCheck("Don't wait for shaders", &asyncShaders,
                         "Less stutter the first time something is drawn; an object may appear a moment late instead."))
            {
                vbfa::options::SetAsyncShaders(asyncShaders);
                ApplyPostProcessing();
            }
#if GAME_WET
            bool refresh = vbfa::options::RefreshGpuMemory();
            if (RowCheck("Refresh GPU memory every frame", &refresh, "Uploads buffers to the GPU again every frame. Only for testing graphics glitches; costs speed."))
            {
                vbfa::options::SetRefreshGpuMemory(refresh);
                xe::gpu::d3d12::vbfa_refresh_memory_every_frame = refresh;
            }
            bool rov = vbfa::options::Rov();
            if (RowCheck("ROV render path (restart)", &rov,
                         "Emulates the console's video memory without render target copies. Can be faster or slower: compare FPS. Needs a restart."))
                vbfa::options::SetRov(rov);
#endif
#if !(GAME_FNC || GAME_DS || GAME_FR || GAME_JWSH || GAME_LP2 || GAME_DWG3 || GAME_QT || GAME_VBFA)
            // Fracture: always off (options.cpp - fighter flicker).
            bool adaptive = vbfa::options::AdaptiveWatch();
            if (RowCheck("Fast memory tracking", &adaptive, "Turn off if textures or models glitch."))
                vbfa::options::SetAdaptiveWatchOption(adaptive);
#endif
#if GAME_WET
            bool gpuWait = vbfa::options::GpuWait();
            if (RowCheck("Low-CPU GPU wait", &gpuWait, "The render thread sleeps while it waits for the GPU instead of spinning."))
                vbfa::options::SetGpuWait(gpuWait);
#endif
            EndRows();
        }

        void TabControls()
        {
            auto pads = vbfa::ConnectedControllers();
            bool any = false;
            for (size_t i = 0; i < pads.size(); i++)
                if (!pads[i].empty())
                {
                    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 0.6f, ImGui::GetCursorPosY() + ImGui::GetFontSize() * 0.4f));
                    ImGui::TextDisabled("Player %zu", i + 1);
                    ImGui::SameLine();
                    ImGui::TextUnformatted(pads[i].c_str());
                    any = true;
                }
            if (!any)
                ImGui::TextDisabled("No controller connected - keyboard and mouse");
            ImGui::Spacing();
            if (BeginRows("controls"))
            {
                bool vibration = vbfa::options::Vibration();
                if (RowCheck("Vibration", &vibration, "Controller rumble."))
                    vbfa::options::SetVibration(vibration);
#if GAME_DWG3
                bool split = vbfa::options::SplitScreen();
                if (RowCheck("Split screen", &split, "A second controller is player 2: press Start on it in the mission menu. Off: every controller is player 1."))
                    vbfa::options::SetSplitScreen(split);
#endif
                int dead = vbfa::options::StickDeadzoneLeft(), deadPick = dead;
                Row("Left stick dead zone", "Turn it up if you drift without touching the stick. 0 is the game's own.");
                Slider("##deadl", &deadPick, 0, 50, "%d%%");
                if (deadPick != dead)
                    vbfa::options::SetStickDeadzoneLeft(deadPick);
                dead = deadPick = vbfa::options::StickDeadzoneRight();
                Row("Right stick dead zone", "Turn it up if the camera turns by itself. 0 is the game's own.");
                Slider("##deadr", &deadPick, 0, 50, "%d%%");
                if (deadPick != dead)
                    vbfa::options::SetStickDeadzoneRight(deadPick);
#if GAME_DS
                bool god = vbfa::options::GodMode();
                if (RowCheck("God mode", &god, "For testing: the game's own cheat - you take no damage."))
                    vbfa::options::SetGodMode(god);
                bool ammo = vbfa::options::InfiniteAmmo();
                if (RowCheck("Infinite ammo", &ammo, "For testing: the game's own cheat."))
                    vbfa::options::SetInfiniteAmmo(ammo);
#endif
                bool aim = vbfa::options::MouseAim();
                if (RowCheck("Mouse aim", &aim, "The mouse turns the camera and aims. F1 or Alt+Tab frees the cursor."))
                    vbfa::options::SetMouseAim(aim);
                int sens = vbfa::options::MouseSensitivity(), pick = sens;
                Row("Mouse sensitivity", "How far the camera turns when the mouse moves.");
                Slider("##sens", &pick, 1, 200);
                if (pick != sens)
                    vbfa::options::SetMouseSensitivity(pick);
                bool invert = vbfa::options::MouseInvertY();
                if (RowCheck("Invert mouse Y", &invert, "Moving the mouse up looks down."))
                    vbfa::options::SetMouseInvertY(invert);
#if GAME_DS || GAME_FR || GAME_JWSH || GAME_LP2 || GAME_QT || GAME_VBFA
                bool native = vbfa::options::MouseNative();
                if (RowCheck("Native mouse look", &native,
                             "The mouse turns the camera directly by an angle (no stick dead zone, acceleration or "
                             "turn speed limit). Off: the mouse acts as the right stick."))
                    vbfa::options::SetMouseNative(native);
#endif
#if GAME_WET
                bool native = vbfa::options::MouseNative();
                if (RowCheck("Native mouse look", &native,
                             "The mouse turns the third-person camera directly by an angle (no stick dead zone, curve "
                             "or speed limit). Off: the mouse goes through the right stick, as the game's own "
                             "camera expects."))
                    vbfa::options::SetMouseNative(native);
                bool direct = vbfa::options::MouseDirect();
                if (RowCheck("Direct mouse aim", &direct, "Outside the normal third-person camera (turrets, vehicles, menus): turns by how far the mouse moves, with no stick speed limit. Off: the mouse acts as a stick there."))
                    vbfa::options::SetMouseDirect(direct);
#endif
                EndRows();
            }
            ImGui::Spacing();
            DrawKeyboard();
        }

#if GAME_LP2
        // Cheats (lp2_cheats.cpp): they work at once, in the middle of a mission too.
        void TabCheats()
        {
            if (!BeginRows("cheats"))
                return;
            bool god = vbfa::options::GodMode();
            if (RowCheck("God mode", &god, "You and the VS you ride take no damage. Falling out of the level still kills."))
                vbfa::options::SetGodMode(god);
            bool ammo = vbfa::options::InfiniteAmmo();
            if (RowCheck("Infinite ammo", &ammo, "Your weapons never run down or reload, and grenades never run out."))
                vbfa::options::SetInfiniteAmmo(ammo);
            bool energy = vbfa::options::InfiniteEnergy();
            if (RowCheck("Infinite thermal energy", &energy, "Your thermal energy fills up the first time you use some, and stays full."))
                vbfa::options::SetInfiniteEnergy(energy);
            bool gauge = vbfa::options::InfiniteGauge();
            if (RowCheck("Infinite Battle Gauge", &gauge, "Dying costs no Battle Gauge, so you can always come back."))
                vbfa::options::SetInfiniteGauge(gauge);
            EndRows();
        }
#endif

#if GAME_VBFA
        // Cheats (vbfa_cheats.cpp): they work at once, in the middle of a fight too.
        void TabCheats()
        {
            if (!BeginRows("cheats"))
                return;
            static const struct { const char* label; const char* help; bool (*get)(); void (*set)(bool); } kRows[] = {
                { "God mode", "Hits take no health off you.", vbfa::options::GodMode, vbfa::options::SetGodMode },
                { "One-hit kills", "Any hit of yours kills an enemy. Turn it off if a boss fight gets stuck.", vbfa::options::OneHitKills, vbfa::options::SetOneHitKills },
                { "Infinite rage", "The rage for your runes stays full.", vbfa::options::InfiniteGauge, vbfa::options::SetInfiniteGauge },
                { "Infinite throwing weapons", "Axes and fire flasks never run out.", vbfa::options::InfiniteAmmo, vbfa::options::SetInfiniteAmmo },
                { "Endless gold", "You never have less than 10,000 gold. It is saved with your game.", vbfa::options::InfiniteGold, vbfa::options::SetInfiniteGold },
            };
            for (const auto& row : kRows)
            {
                bool on = row.get();
                if (RowCheck(row.label, &on, row.help))
                    row.set(on);
            }
            EndRows();
        }
#endif
#if GAME_QT
        // Cheats (qt_cheats.cpp): they work at once, in the middle of a fight too.
        void TabCheats()
        {
            if (!BeginRows("cheats"))
                return;
            bool god = vbfa::options::GodMode();
            if (RowCheck("God mode", &god, "Hits take no life off you. Falling out of the level still kills."))
                vbfa::options::SetGodMode(god);
            bool ammo = vbfa::options::InfiniteAmmo();
            if (RowCheck("Infinite ammo", &ammo, "Your weapons never run down or need reloading."))
                vbfa::options::SetInfiniteAmmo(ammo);
            bool kills = vbfa::options::OneHitKills();
            if (RowCheck("One-hit kills", &kills, "Any hit on an enemy kills it. Turn it off if a boss fight gets stuck."))
                vbfa::options::SetOneHitKills(kills);
            EndRows();
        }
#endif

#if GAME_DWG3
        // Cheats (qt_cheats.cpp): they work at once, in the middle of a mission too.
        void TabCheats()
        {
            if (!BeginRows("cheats"))
                return;
            static const struct { const char* label; const char* help; int player, cheat; } kRows[] = {
                { "Player 1: God mode", "Player 1's armor never drops.", 0, vbfa::options::kCheatGod },
                { "Player 1: Infinite SP", "Player 1's SP gauge stays full: SP attacks whenever you like.", 0, vbfa::options::kCheatSp },
                { "Player 1: Infinite boost", "Player 1's boost gauge stays full: dash as long as you like.", 0, vbfa::options::kCheatBoost },
                { "Player 2: God mode", "Split screen: player 2's armor never drops.", 1, vbfa::options::kCheatGod },
                { "Player 2: Infinite SP", "Split screen: player 2's SP gauge stays full.", 1, vbfa::options::kCheatSp },
                { "Player 2: Infinite boost", "Split screen: player 2's boost gauge stays full.", 1, vbfa::options::kCheatBoost },
            };
            for (auto& row : kRows)
            {
                bool on = vbfa::options::PlayerCheat(row.player, row.cheat);
                if (RowCheck(row.label, &on, row.help))
                    vbfa::options::SetPlayerCheat(row.player, row.cheat, on);
            }
            EndRows();
        }
#endif

#if GAME_JWSH
        // Cheats: the game's own damage and Tequila settings (ini_override.cpp), read when it starts.
        void TabCheats()
        {
            ImGui::TextDisabled("Cheats take effect the next time the game starts.");
            ImGui::Spacing();
            if (!BeginRows("cheats"))
                return;
            bool god = vbfa::options::GodMode();
            if (RowCheck("God mode", &god, "You take no damage."))
                vbfa::options::SetGodMode(god);
            bool oneHit = vbfa::options::OneHitKills();
            if (RowCheck("One-hit kills", &oneHit, "Enemies go down in one shot (bosses take more)."))
                vbfa::options::SetOneHitKills(oneHit);
            bool tequila = vbfa::options::InfiniteTequila();
            if (RowCheck("Infinite Tequila Time", &tequila, "The slow-motion meter never runs out."))
                vbfa::options::SetInfiniteTequila(tequila);
            bool bombs = vbfa::options::FastBombs();
            if (RowCheck("Fast Tequila Bombs", &bombs, "The Tequila Bomb meter fills after a few stars."))
                vbfa::options::SetFastBombs(bombs);
            EndRows();
        }
#endif

        void DrawSettings(ImGuiIO& io, float scale)
        {
            // Laid out as the game's Options screen: the silver band with the section's name on its
            // blue plate, the sections down the left (the controller's "ring" in the code
            // below), the options in the dark panel, a line of help, and the prompts in the foot.
            ApplyStyle(scale);
            const float em = ImGui::GetFontSize(), u = std::max(1.0f, em / 16.0f);
            ImVec2 size(std::min(em * 56, io.DisplaySize.x * 0.97f), std::min(em * 33, io.DisplaySize.y * 0.95f));
            // In the middle, on opening and whenever the screen (or the text) changes size.
            static ImVec4 placed;
            bool moved = placed.x != io.DisplaySize.x || placed.y != io.DisplaySize.y || placed.z != size.x || placed.w != size.y;
            placed = ImVec4(io.DisplaySize.x, io.DisplaySize.y, size.x, size.y);
            ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - size.x) * 0.5f, (io.DisplaySize.y - size.y) * 0.5f),
                                    moved ? ImGuiCond_Always : ImGuiCond_Appearing);
            ImGui::SetNextWindowSize(size);
            bool open = true;
            // Focus on opening, and after a controller press only if nothing has focus
            // (taking it every press closed an open drop-down list).
            if (!s_settingsShown || (s_padFocus && !ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow)))
                ImGui::SetNextWindowFocus();   // so the controller drives this window
            s_padFocus = false;
            if (!s_settingsShown)
            {
                s_focusRow = 0;
                s_focusSection = io.BackendFlags & ImGuiBackendFlags_HasGamepad ? 3 : 0;
            }
            s_settingsShown = true;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            bool visible = ImGui::Begin("Viking: Battle for Asgard Recompiled###settings", &open,
                                        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleVar();
            if (!visible)
            {
                ImGui::End();
                return;
            }

            struct Section { const char* name; const char* hint; std::function<void()> draw; };
            const Section sections[] = {
                { "General", "Language, button prompts and saves.", [&] { TabGeneral(); } },
                { "Display", "Window, resolution, field of view and V-Sync.", [&] { TabDisplay(); } },
                { "Graphics", "Anti-aliasing, scaling and the look of the picture.", [&] { TabGraphics(); } },
                { "Performance", "Frame rate and shader loading.", [&] { TabPerformance(); } },
                { "Controls", "Controller, mouse and keyboard.", [&] { TabControls(); } },
#if GAME_LP2
                { "Cheats", "God mode, ammo, thermal energy and the Battle Gauge.", [&] { TabCheats(); } },
#endif
#if GAME_VBFA
                { "Cheats", "God mode, one-hit kills, rage, throwing weapons and gold.", [&] { TabCheats(); } },
#endif
#if GAME_QT
                { "Cheats", "God mode, infinite ammo and one-hit kills.", [&] { TabCheats(); } },
#endif
#if GAME_DWG3
                { "Cheats", "God mode, infinite SP and infinite boost, for each player.", [&] { TabCheats(); } },
#endif
                { "Achievements", "What you have unlocked so far.", [&] { DrawAchievements(scale); } },
            };
            constexpr int count = int(std::size(sections));
            s_tabCount = count;
            if (s_tabRequest >= 0)   // LB / RB
                s_tabCurrent = s_tabRequest;
            s_tabRequest = -1;
            s_tabCurrent = std::clamp(s_tabCurrent, 0, count - 1);
            s_hint = nullptr;
            s_rowFocus = s_rowFocusNext;
            s_rowFocusNext = 0;
            s_rowSeen = false;
            s_stopNow = -1;
            s_stopOn = -1;

            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 wp = ImGui::GetWindowPos(), we(wp.x + size.x, wp.y + size.y);
            const float headH = em * 3.7f, hintH = em * 1.9f, footH = em * 2.9f;
            const ImVec2 bodyLo(wp.x, wp.y + headH), bodyHi(we.x, we.y - footH - hintH);

            // ---- The page: the game shows through a dark, warm glass ----
            Down(dl, wp, we, IM_COL32(26, 21, 15, 196), IM_COL32(12, 10, 7, 214));
            const float titleY = Band(dl, wp, ImVec2(we.x, wp.y + headH), em);
            // ---- Heading ----
            {
                const float half = em * 0.80f, mid = (wp.x + we.x) * 0.5f, ts = em * 1.5f, halfW = em * 8.2f;
                const char* name = sections[s_tabCurrent].name;
                Plate(dl, mid, titleY, halfW, half, em);
                const float room = halfW * 2 - em * 3.0f, w = std::min(Carved(nullptr, ts, wp, 0, name), room);
                Carved(dl, ts, ImVec2(mid - w * 0.5f, titleY), kWhite, name, room);
                // The game's name at the left of the band, the version and the close cross at the right.
                Carved(dl, em * 0.92f, ImVec2(wp.x + em * 1.1f, titleY - em * 0.42f), kBlack, "Viking: Battle for Asgard", em * 13.0f);
                Lettered(dl, em * 0.84f, ImVec2(wp.x + em * 1.1f, titleY + em * 0.48f), kBlack, "Recompiled for PC");
                const float vs = em * 0.92f, close = em * 1.6f, vw = Lettered(nullptr, vs, wp, 0, VBFA_VERSION);
                Lettered(dl, vs, ImVec2(we.x - close - em * 1.1f - vw, titleY), kBlack, VBFA_VERSION);
                const ImVec2 cl(we.x - close - em * 0.6f, titleY - close * 0.5f);
                ImGui::SetCursorScreenPos(cl);
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                if (ImGui::InvisibleButton("##close", ImVec2(close, close)))
                    open = false;
                ImGui::PopItemFlag();
                const ImU32 col = ImGui::IsItemHovered() ? kBlue : IM_COL32(26, 30, 36, 255);
                const ImVec2 x(cl.x + close * 0.5f, cl.y + close * 0.5f);
                const float d = em * 0.34f;
                dl->AddLine(ImVec2(x.x - d, x.y - d), ImVec2(x.x + d, x.y + d), col, 2.5f * u);
                dl->AddLine(ImVec2(x.x + d, x.y - d), ImVec2(x.x - d, x.y + d), col, 2.5f * u);
            }

            // ---- The sections: the chosen one glowing ----
            const float listR = wp.x + std::min(em * 14.5f, size.x * 0.27f);
            const float pitch = std::min(em * 2.5f, (bodyHi.y - bodyLo.y - em * 1.5f) / count);
            auto itemY = [&](int i) { return bodyLo.y + em * 1.2f + (i + 0.5f) * pitch; };
            const int litBefore = s_sectionLit;
            s_sectionLit = -1;
            for (int i = 0; i < count; i++)
            {
                float y = itemY(i);
                ImGui::SetCursorScreenPos(ImVec2(wp.x, y - pitch * 0.45f));
                ImGui::PushID(i);
                if (ImGui::InvisibleButton("section", ImVec2(listR - wp.x, pitch * 0.9f)))
                {
                    s_tabCurrent = i;
                    if (io.NavVisible)   // picked with a controller: on to its options
                        s_focusRow = 2;
                }
                if (s_focusSection > 0 && i == s_tabCurrent)
                {
                    s_focusSection--;
                    FocusItem();
                }
                if (ImGui::IsItemFocused() && io.NavVisible)
                {
                    // Moving along the ring shows each section; coming back to it from
                    // the options or the foot lands on the one that is showing.
                    s_sectionLit = i;
                    if (i != s_tabCurrent && !s_focusSection)
                    {
                        if (litBefore >= 0)
                            s_tabCurrent = i;
                        else
                            s_focusSection = 1;
                    }
                }
                ImGui::PopID();
                bool on = i == s_tabCurrent, focus = ImGui::IsItemFocused() && io.NavVisible, hot = ImGui::IsItemHovered() || focus;
                if (hot)
                    s_hint = sections[i].hint;
                const float top = y - pitch * 0.36f, bottom = y + pitch * 0.36f, ts = em * 1.22f, x0 = wp.x + em * 0.5f;
                if (on || hot)
                    Lit(dl, ImVec2(x0, top), ImVec2(listR, bottom), on ? 1.0f : 0.45f);
                const float room = listR - x0 - em, w = std::min(Carved(nullptr, ts, wp, 0, sections[i].name), room);
                Carved(dl, ts, ImVec2((x0 + listR - w) * 0.5f, y), on || hot ? kWhite : kBone, sections[i].name, room);
            }

            // ---- The options, in the dark panel ----
            const float panelX = listR + em * 1.7f, panelTop = bodyLo.y + em * 1.45f;
            Panel(dl, ImVec2(listR + em * 0.8f, bodyLo.y + em * 0.9f), ImVec2(we.x - em * 1.1f, bodyHi.y - em * 0.2f), em);
            ImGui::SetCursorScreenPos(ImVec2(panelX, panelTop));
            ImGui::PushID(s_tabCurrent);   // each section keeps its own scroll position
            if (ImGui::BeginChild("options", ImVec2(we.x - panelX - em * 1.8f, bodyHi.y - panelTop - em * 0.75f), false,
                                  ImGuiWindowFlags_NavFlattened))
            {
                Scroll();
                sections[s_tabCurrent].draw();
            }
            s_inOptions = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
            s_focusRow = s_rowSeen ? s_focusRow : 0;
            ImGui::EndChild();
            ImGui::PopID();

            // ---- The help line, under the panel ----
            {
                const char* hint = s_hint ? s_hint : sections[s_tabCurrent].hint;
                const float room = size.x - em * 4.0f, ts = em * 1.0f, w = std::min(Lettered(nullptr, ts, wp, 0, hint), room);
                Lettered(dl, ts, ImVec2((wp.x + we.x - w) * 0.5f, bodyHi.y + hintH * 0.5f), kBone, hint, room);
            }
            Foot(dl, ImVec2(wp.x + em * 1.1f, we.y - footH + em * 0.25f), ImVec2(we.x - em * 1.1f, we.y - em * 0.55f), em);

            // ---- The foot: what it can do, and the buttons ----
            const float footY = we.y - footH * 0.5f - em * 0.15f;   // its middle
            ImGui::SetCursorScreenPos(ImVec2(wp.x + em * 2.2f, footY - em * 0.8f));
            if (CutButton("Reset to defaults"))
                ImGui::OpenPopup("Reset all options?");
            Stop(0);
            ImGui::SameLine(0, em * 0.6f);
            if (CutButton("Handheld preset"))
                ImGui::OpenPopup("Use the handheld preset?");
            Stop(1);
            ImGui::SameLine(0, em * 0.6f);
            if (CutButton("Quit to desktop", true))
                ImGui::OpenPopup("Quit Viking: Battle for Asgard?");
            Stop(2);
            s_stopCount = s_stopNow + 1;
            s_stopWant = -1;
            {
                int prompts = vbfa::options::ButtonPrompts();   // 0 automatic, 2 PlayStation
                bool pad = false, ps = prompts == 2;
                for (auto& name : vbfa::ConnectedControllers())
                    if (!name.empty())
                    {
                        pad = true;
                        if (prompts == 0 && (name.find("PS") != std::string::npos || name.find("Dual") != std::string::npos))
                            ps = true;
                    }
                if (prompts == 3 || (prompts == 0 && vbfa::KeyboardInUse()))
                    pad = false;
                float y = footY, x = we.x - em * 2.2f, ts = em * 0.98f;
                auto words = [&](const char* text) {   // right to left
                    x -= Measure(ImGui::GetFont(), ts, text).x;
                    dl->AddText(ImGui::GetFont(), ts, ImVec2(x, y - ts * 0.55f), kWhite, text);
                    x -= em * 0.4f;
                };
                auto key = [&](const char* text, ImU32 col, bool round) {
                    ImFont* font = s_fontBold ? s_fontBold : ImGui::GetFont();
                    float ks = em * 0.78f, w = Measure(font, ks, text).x, hh = em * 0.6f, hw = round ? hh : w * 0.5f + em * 0.4f;
                    ImVec2 c(x - hw, y);
                    if (round)
                        dl->AddCircleFilled(c, hh, col, 32);
                    else
                    {
                        dl->AddRectFilled(ImVec2(c.x - hw, y - hh), ImVec2(c.x + hw, y + hh), col, em * 0.25f);
                        if (ps && pad)
                            dl->AddRect(ImVec2(c.x - hw, y - hh), ImVec2(c.x + hw, y + hh), IM_COL32(176, 181, 190, 255), em * 0.25f);
                    }
                    dl->AddText(font, ks, ImVec2(c.x - w * 0.5f, y - ks * 0.54f), IM_COL32_WHITE, text);
                    x -= hw * 2 + em * 0.25f;
                };
                // PlayStation's own: a dark button with a pale rim and its sign in colour.
                auto psButton = [&](bool cross) {
                    const float hh = em * 0.66f, k = hh * 0.40f, line = std::max(1.2f, hh * 0.15f);
                    const ImVec2 c(x - hh, y);
                    dl->AddCircleFilled(c, hh, IM_COL32(176, 181, 190, 255), 48);
                    dl->AddCircleFilled(c, hh - std::max(1.0f, hh * 0.09f), IM_COL32(36, 37, 42, 255), 48);
                    if (cross)
                    {
                        dl->AddLine(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), IM_COL32(124, 178, 240, 255), line);
                        dl->AddLine(ImVec2(c.x - k, c.y + k), ImVec2(c.x + k, c.y - k), IM_COL32(124, 178, 240, 255), line);
                    }
                    else
                        dl->AddCircle(c, hh * 0.48f, IM_COL32(246, 92, 98, 255), 48, line);
                    x -= hh * 2 + em * 0.25f;
                };
                const ImU32 keyGrey = ps ? IM_COL32(36, 37, 42, 255) : IM_COL32(72, 76, 84, 255);
                if (pad)
                {
                    words("Back");
                    if (ps)
                        psButton(false);
                    else
                        key("B", IM_COL32(176, 58, 62, 255), true);
                    x -= em * 0.5f;
                    words("Select");
                    if (ps)
                        psButton(true);
                    else
                        key("A", IM_COL32(66, 150, 72, 255), true);
                    x -= em * 0.5f;
                    words("Section");
                    key(ps ? "R1" : "RB", keyGrey, false);
                    key(ps ? "L1" : "LB", keyGrey, false);
                }
                else
                {
                    words("Close");
                    key("F1", keyGrey, false);
                }
            }

            if (ImGui::BeginPopupModal("Reset all options?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                Brackets();
                ImGui::TextUnformatted("Every option goes back to its default.");
                ImGui::TextDisabled("Kept: key bindings, window and display, resolution, anti-aliasing and filter.");
                ImGui::Spacing();
                if (CutButton("Reset"))
                {
                    vbfa::options::ResetDefaults();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (CutButton("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            if (ImGui::BeginPopupModal("Use the handheld preset?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                Brackets();
                ImGui::TextUnformatted("For handheld PCs (Ryzen Z1 Extreme and similar):");
                ImGui::TextDisabled("720p upscaled with AMD FSR, FXAA, 40 FPS, V-Sync on, shaders built before play.");
                ImGui::TextDisabled("The resolution and V-Sync change at the next start.");
                ImGui::Spacing();
                if (CutButton("Apply"))
                {
                    vbfa::options::ApplyHandheldPreset();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (CutButton("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            if (ImGui::BeginPopupModal("Quit Viking: Battle for Asgard?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                Brackets();
                ImGui::TextUnformatted("Progress since the last checkpoint will be lost.");
                ImGui::Spacing();
                if (CutButton("Quit", true))
                {
                    vbfa::renderer_host::Log("Quit to desktop (settings)");
                    vbfa::renderer_host::ExitProcess();
                }
                ImGui::SameLine();
                if (CutButton("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            // VBFA_MENU_TRACE=1: log where the cursor is whenever it moves (tests).
            static const bool trace = std::getenv("VBFA_MENU_TRACE") != nullptr;
            if (trace)
            {
                static std::string before;
                std::string now = std::string(sections[s_tabCurrent].name) + " / " +
                                  (s_rowFocusNext ? "option " + s_cursorOn : s_sectionLit >= 0 ? std::string("ring")
                                   : s_stopOn >= 0 && s_stopOn == s_stopCount - 1 ? "foot " + std::to_string(s_colOn)
                                   : s_stopOn >= 0 ? "line " + std::to_string(s_stopOn) + "." + std::to_string(s_colOn)
                                   : ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) ? std::string("pop-up") : std::string("elsewhere"));
                if (now != before)
                    vbfa::renderer_host::Log(("F1 cursor: " + now).c_str());
                before = now;
            }
            ImGui::End();
            if (!open)
                s_overlayOpen = false;
        }

        double fps_ = 0;
        uint32_t fpsFrames_ = 0;
        std::chrono::steady_clock::time_point fpsStart_ = std::chrono::steady_clock::now();
    };

    // UI thread: make sure the overlay dialog exists if anything needs drawing.
    void UpdateOverlay()
    {
        if (!s_imgui)
            return;
        if (!s_overlay && (vbfa::textentry::Active() || s_overlayOpen || vbfa::options::ShowFps() || PopupPending() || s_quitHold >= 0 ||
                           vbfa::photo::Active() || !vbfa::photo::Toast().empty()))
            s_overlay = new OverlayDialog(s_imgui.get());
    }

    // UI thread, after the presenter is attached.
    void SetUpOverlay()
    {
        auto* presenter = s_graphics->presenter();
        s_immediateDrawer = s_graphics->provider()->CreateImmediateDrawer();
        if (!s_immediateDrawer)
        {
            vbfa::renderer_host::Log("Renderer: no immediate drawer - settings overlay unavailable");
            return;
        }
        s_immediateDrawer->SetPresenter(presenter);
        s_imgui = std::make_unique<xe::ui::ImGuiDrawer>(s_window->window.get(), 64);
        LoadOverlayFonts(s_imgui->GetIO());   // before the font texture is built
        s_imgui->SetPresenterAndImmediateDrawer(presenter, s_immediateDrawer.get());
        ApplyPostProcessing();
        if (vbfa::options::Fullscreen())
            s_window->app->CallInUIThreadDeferred([] { s_window->window->SetFullscreen(true); });
        UpdateOverlay();
    }
#endif

    // F8 burst capture: every newly presented frame for the next 48 frames, kept in
    // memory while capturing (so saving doesn't slow the capture), then written as

    // VBFA_PASS_PROBE_AT=<seconds>: at that time, switch off each drawing pass
    // (by shader) in turn for a few frames and measure the centre column of the
    // picture - for the dark line down the middle at 1440p / 4K. One line per
    // pass in vbfa.log ("PASS PROBE: ..."); the pass whose removal takes the
    // line away is the one that makes it. Stand still while it runs (~20 s).
    struct ProbeMetric { double centre = 0, control = 0, mean = 0; bool ok = false; };

    ProbeMetric MeasureCentre()
    {
        ProbeMetric m;
        xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
        xe::ui::RawImage img;
        if (!presenter || !presenter->CaptureGuestOutput(img) || img.width < 64 || img.height < 8)
            return m;
        auto lum = [&](uint32_t x, uint32_t y) {
            const uint8_t* p = img.data.data() + y * img.stride + x * 4;
            return (p[0] + p[1] + p[2]) / 3.0;
        };
        uint32_t c = img.width / 2 - 1, k = img.width / 2 - 41;
        double sc = 0, sk = 0, sm = 0;
        for (uint32_t y = 0; y < img.height; y++)
        {
            sc += lum(c, y) - (lum(c - 1, y) + lum(c + 1, y)) / 2;
            sk += lum(k, y) - (lum(k - 1, y) + lum(k + 1, y)) / 2;
            sm += lum(c + 20, y);
        }
        m.centre = sc / img.height;
        m.control = sk / img.height;
        m.mean = sm / img.height;
        m.ok = true;
        return m;
    }

    void WaitSwaps(uint32_t n)
    {
        auto* cp = s_graphics ? s_graphics->command_processor() : nullptr;
        if (!cp)
            return;
        uint32_t start = cp->vbfa_swap_count();
        auto t0 = std::chrono::steady_clock::now();
        while (cp->vbfa_swap_count() - start < n && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    void PassProbeThread(void*)
    {
        char text[256];
        {
            std::lock_guard lock(xe::gpu::vbfa_shaders_lock);
            xe::gpu::vbfa_shaders_seen.clear();
        }
        xe::gpu::vbfa_collect_shaders = true;
        WaitSwaps(3);
        xe::gpu::vbfa_collect_shaders = false;
        std::vector<std::pair<uint64_t, uint32_t>> shaders;
        {
            std::lock_guard lock(xe::gpu::vbfa_shaders_lock);
            shaders.assign(xe::gpu::vbfa_shaders_seen.begin(), xe::gpu::vbfa_shaders_seen.end());
        }
        std::snprintf(text, sizeof(text), "PASS PROBE: %zu shaders in use", shaders.size());
        vbfa::renderer_host::Log(text);
        for (int i = 0; i < 3; i++)
        {
            WaitSwaps(2);
            ProbeMetric m = MeasureCentre();
            std::snprintf(text, sizeof(text), "PASS PROBE: nothing skipped: centre %.2f (control %.2f, brightness %.0f)",
                          m.centre, m.control, m.mean);
            vbfa::renderer_host::Log(text);
        }
        for (auto& [hash, count] : shaders)
        {
            xe::gpu::vbfa_skip_shader = hash;
            WaitSwaps(4);
            ProbeMetric m = MeasureCentre();
            xe::gpu::vbfa_skip_shader = 0;
            std::snprintf(text, sizeof(text),
                          "PASS PROBE: skip %016llX (%u draws in 3 frames): centre %.2f (control %.2f, brightness %.0f)",
                          (unsigned long long)hash, count, m.centre, m.control, m.mean);
            vbfa::renderer_host::Log(text);
            WaitSwaps(2);
        }
        vbfa::renderer_host::Log("PASS PROBE: done");
    }

    // frames/burst_<run>_<index>_swap<count>.png.
    std::atomic<bool> s_burstRunning{ false };

    void BurstThread(void*)
    {
        static int run = 0;
        run++;
        struct Shot { uint32_t swap; xe::ui::RawImage image; };
        vbfa::renderer_host::StartWatchTrace();
        std::vector<Shot> shots;
        uint32_t last = 0xFFFFFFFF;
        // VBFA_BURST_FRAMES=<n> (default 48) and VBFA_BURST_SCALE=<1..4> (each
        // frame shrunk by that factor, so a long burst at 4K fits in memory:
        // 360 frames at 2 = 1920x1080, about 3 GB while capturing).
        size_t wantFrames = 48;
        if (const char* v = std::getenv("VBFA_BURST_FRAMES"))
            wantFrames = std::clamp<size_t>(size_t(std::atoi(v)), 1, 2000);
        uint32_t scale = 1;
        if (const char* v = std::getenv("VBFA_BURST_SCALE"))
            scale = std::clamp<uint32_t>(uint32_t(std::atoi(v)), 1, 4);
        auto start = std::chrono::steady_clock::now();
        auto limit = std::chrono::seconds(10 + wantFrames / 15);
        while (shots.size() < wantFrames && std::chrono::steady_clock::now() - start < limit)
        {
            auto* cp = s_graphics ? s_graphics->command_processor() : nullptr;
            xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
            uint32_t swap = cp ? cp->vbfa_swap_count() : 0;
            if (!presenter || swap == last)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                continue;
            }
            last = swap;
            vbfa::renderer_host::TraceEvent('C', swap, uint32_t(shots.size()));
            Shot shot{ swap, {} };
            if (presenter->CaptureGuestOutput(shot.image) && shot.image.width)
            {
                if (scale > 1)
                {
                    // Box filter down to width/scale x height/scale, still RGBA.
                    xe::ui::RawImage& src = shot.image;
                    uint32_t w = src.width / scale, h = src.height / scale;
                    std::vector<uint8_t> out(size_t(w) * h * 4);
                    uint32_t n = scale * scale;
                    for (uint32_t y = 0; y < h; y++)
                        for (uint32_t x = 0; x < w; x++)
                            for (uint32_t c = 0; c < 3; c++)
                            {
                                uint32_t sum = 0;
                                for (uint32_t dy = 0; dy < scale; dy++)
                                {
                                    const uint8_t* row = src.data.data() + size_t(y * scale + dy) * src.stride;
                                    for (uint32_t dx = 0; dx < scale; dx++)
                                        sum += row[(x * scale + dx) * 4 + c];
                                }
                                out[(size_t(y) * w + x) * 4 + c] = uint8_t(sum / n);
                            }
                    src.data = std::move(out);
                    src.width = w;
                    src.height = h;
                    src.stride = w * 4;
                }
                shots.push_back(std::move(shot));
            }
        }
        std::error_code ec;
        std::filesystem::create_directories("frames", ec);
        {
            char traceName[64];
            std::snprintf(traceName, sizeof(traceName), "frames/burst_%d_trace.txt", run);
            vbfa::renderer_host::StopWatchTrace(traceName);
        }
        for (size_t i = 0; i < shots.size(); i++)
        {
            auto& img = shots[i].image;
            // RawImage is RGBA (alpha ignored); stb wants tightly packed RGB.
            std::vector<uint8_t> rgb(size_t(img.width) * img.height * 3);
            for (uint32_t y = 0; y < img.height; y++)
                for (uint32_t x = 0; x < img.width; x++)
                    std::memcpy(&rgb[(size_t(y) * img.width + x) * 3], img.data.data() + y * img.stride + x * 4, 3);
            char name[96];
            std::snprintf(name, sizeof(name), "frames/burst_%d_%02zu_swap%u.png", run, i, shots[i].swap);
            stbi_write_png(name, int(img.width), int(img.height), 3, rgb.data(), int(img.width) * 3);
        }
        char text[128];
        std::snprintf(text, sizeof(text), "Renderer: F8 burst %d: saved %zu frames to frames\\burst_%d_*.png", run, shots.size(), run);
        vbfa::renderer_host::Log(text);
        s_burstRunning = false;
    }

    // Snapshots of the guest output (what the GPU produced, before the window):
    // with VBFA_SNAPSHOTS=1, one every 5 s for the first 2 minutes into "frames/", each logged
    // with its average brightness, to tell rendering problems from presentation
    // problems. VBFA_DUMP_FRAMES=<folder> / VBFA_DUMP_INTERVAL=<ms> dump continuously.
    void DumpThread(void*)
    {
        const char* env = std::getenv("VBFA_DUMP_FRAMES");
        std::filesystem::path dir = env ? env : "frames";
        int interval = std::getenv("VBFA_DUMP_INTERVAL") ? std::atoi(std::getenv("VBFA_DUMP_INTERVAL")) : (env ? 1000 : 5000);
        int limit = env ? 1 << 30 : 24;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (int n = 0; n < limit; n++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(interval));
            xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
            xe::ui::RawImage image;
            if (!presenter || !presenter->CaptureGuestOutput(image) || !image.width)
            {
                char text[96];
                std::snprintf(text, sizeof(text), "Renderer: snapshot %d: no guest output yet", n);
                vbfa::renderer_host::Log(text);
                continue;
            }
            char name[64];
            std::snprintf(name, sizeof(name), "frame_%05d.ppm", n);
            FILE* f = std::fopen((dir / name).string().c_str(), "wb");
            uint64_t sum = 0;
            std::vector<uint8_t> row(size_t(image.width) * 3);
            if (f)
                std::fprintf(f, "P6\n%u %u\n255\n", image.width, image.height);
            for (uint32_t y = 0; y < image.height; y++)
            {
                const uint8_t* src = image.data.data() + y * image.stride;
                for (uint32_t x = 0; x < image.width; x++)
                {
                    std::memcpy(&row[x * 3], src + x * 4, 3);
                    sum += src[x * 4] + src[x * 4 + 1] + src[x * 4 + 2];
                }
                if (f)
                    std::fwrite(row.data(), 1, row.size(), f);
            }
            if (f)
                std::fclose(f);
            if (const char* probe = std::getenv("VBFA_PROBE_PHYS"))  // "addr:len,addr:len" (hex)
            {
                std::string spec(probe);
                for (size_t p = 0; p < spec.size();)
                {
                    size_t e = spec.find(',', p);
                    if (e == std::string::npos) e = spec.size();
                    unsigned a = 0, l = 0;
                    std::sscanf(spec.substr(p, e - p).c_str(), "%x:%x", &a, &l);
                    uint64_t t = 0; unsigned nz = 0;
                    for (unsigned i = 0; i < l; i++) { uint8_t b = s_memory->TranslatePhysical(a)[i]; t += b; nz += b != 0; }
                    if (std::getenv("VBFA_PROBE_SAVE"))
                    {
                        char fn[64];
                        std::snprintf(fn, sizeof(fn), "probe_%08X_%d.bin", a, n);
                        if (FILE* pf = std::fopen((dir / fn).string().c_str(), "wb"))
                        {
                            std::fwrite(s_memory->TranslatePhysical(a), 1, l, pf);
                            std::fclose(pf);
                        }
                    }
                    char line[160];
                    std::snprintf(line, sizeof(line), "Renderer: probe %08X+%X: sum %llu, nonzero bytes %u", a, l, (unsigned long long)t, nz);
                    vbfa::renderer_host::Log(line);
                    p = e + 1;
                }
            }
            if (std::getenv("VBFA_PROBE_FETCH"))
            {
                auto& r = s_graphics->register_file()->values;
                char line[200];
                std::snprintf(line, sizeof(line), "Renderer: RB_COLOR_MASK %08X RB_COLOR_INFO %08X RB_BLENDCONTROL0 %08X RB_COLORCONTROL %08X RB_MODECONTROL %08X SQ_PS_CONST %08X",
                              r[0x2104], r[0x2001], r[0x2201], r[0x2202], r[0x2208], r[0x2181]);
                vbfa::renderer_host::Log(line);
            }
            if (std::getenv("VBFA_PROBE_FETCH"))
                for (uint32_t c : { 0u, 1u, 2u, 3u, 254u, 255u })
                {
                    const float* v = reinterpret_cast<const float*>(&s_graphics->register_file()->values[0x4000 + (256 + c) * 4]);
                    char line[160];
                    std::snprintf(line, sizeof(line), "Renderer: ps c%u = %g %g %g %g", c, v[0], v[1], v[2], v[3]);
                    vbfa::renderer_host::Log(line);
                }
            if (std::getenv("VBFA_PROBE_FETCH"))
                for (uint32_t t = 0; t < 4; t++)
                {
                    const uint32_t* v = &s_graphics->register_file()->values[0x4800 + t * 6];
                    char line[160];
                    std::snprintf(line, sizeof(line), "Renderer: tf%u = %08X %08X %08X %08X %08X %08X", t, v[0], v[1], v[2], v[3], v[4], v[5]);
                    vbfa::renderer_host::Log(line);
                }
            char text[160];
            std::snprintf(text, sizeof(text), "Renderer: snapshot %d: %ux%u guest output, average brightness %.1f/255 (%s)", n,
                          image.width, image.height, double(sum) / (3.0 * image.width * image.height),
                          (dir / name).string().c_str());
            vbfa::renderer_host::Log(text);
        }
    }
}

namespace vbfa::prompts
{
    bool ReplaceTexture(uint32_t format, uint32_t w, uint32_t h, bool tiled, uint32_t endian, uint32_t pitch,
                        const uint8_t* data, uint32_t& scale, std::vector<uint8_t>* rgba);
}

namespace vbfa::hdmap
{
    bool Replace(uint32_t format, uint32_t w, uint32_t h, bool tiled, uint32_t endian, uint32_t pitch,
                 const uint8_t* data, uint32_t& scale, std::vector<uint8_t>* rgba);   // qt_hdmap.cpp
}

namespace vbfa::renderer
{
    bool DecodePng(const std::vector<uint8_t>& png, int& w, int& h, std::vector<uint8_t>& rgba)
    {
        int n = 0;
        stbi_uc* px = png.empty() ? nullptr : stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &n, 4);
        if (!px)
            return false;
        rgba.assign(px, px + size_t(w) * h * 4);
        stbi_image_free(px);
        return true;
    }

    bool Enabled()
    {
        const char* e = std::getenv("VBFA_RENDERER");
        return !(e && e[0] == '0');
    }

    bool Running() { return s_running.load(); }

    std::string s_shaderCacheRoot;
    void SetShaderCacheRoot(const std::string& path) { s_shaderCacheRoot = path; }

    bool Start(uint8_t* membase, uint32_t titleId)
    {
        // In-world button prompts (prompts.cpp) are redrawn as draws first read them.
        // (WET and Fracture - its button icons are textures in memory too, see
        // prompts.cpp. Not Conan: nothing to redraw there, and the check costs a
        // few percent of the GPU thread's time on every draw.)
        if (GAME_WET || GAME_FR || GAME_DWG3 || (GAME_JWSH && std::getenv("VBFA_DUMP_UI_TEXTURES")))
        xe::gpu::vbfa_texture_seen = [](uint32_t phys, uint8_t* data, uint32_t format, uint32_t w, uint32_t h,
                                       bool tiled, uint32_t endian, uint32_t pitch, uint32_t mipPhys,
                                       uint8_t* mipData, uint32_t mipSize, uint32_t baseSize) {
            vbfa::renderer_host::WorldTextureSeen(phys, data, format, w, h, tiled, endian, pitch, mipPhys, mipData,
                                                 mipSize, baseSize);
        };
        if (GAME_JWSH || GAME_LP2 || GAME_QT || GAME_VBFA)
            xe::gpu::vbfa_texture_replace = [](uint32_t format, uint32_t w, uint32_t h, bool tiled, uint32_t endian,
                                               uint32_t pitch, const uint8_t* data, uint32_t& scale,
                                               std::vector<uint8_t>* rgba) {
                return vbfa::prompts::ReplaceTexture(format, w, h, tiled, endian, pitch, data, scale, rgba);
            };
#if GAME_DWG3
        // The mission map and its icons in high resolution.
        xe::gpu::vbfa_texture_replace = [](uint32_t format, uint32_t w, uint32_t h, bool tiled, uint32_t endian,
                                           uint32_t pitch, const uint8_t* data, uint32_t& scale,
                                           std::vector<uint8_t>* rgba) {
            return vbfa::hdmap::Replace(format, w, h, tiled, endian, pitch, data, scale, rgba);
        };
#endif
        if (s_running)
            return true;
        cvars::log_to_stdout = false;
        {
            // The last run's GPU log is kept as xenia_gpu_prev.log (as vbfa.log).
            std::error_code ec;
            if (std::filesystem::exists("xenia_gpu.log", ec))
                std::filesystem::rename("xenia_gpu.log", "xenia_gpu_prev.log", ec);
        }
        cvars::log_file = "xenia_gpu.log";
        // Present from the window's thread on WM_PAINT (Xenia's most conservative mode).
        cvars::host_present_from_non_ui_thread = false;
        if (const char* dir = std::getenv("VBFA_DUMP_SHADERS"))
            cvars::dump_shaders = dir;
        // Warnings and errors only by default: at the info level Xenia logs every
        // texture upload and shader, megabytes a minute.
        cvars::log_level = 1;
        // Rendering resolution: the game's 1280x720 times the option's scale.
        cvars::draw_resolution_scale_x = int32_t(s_resolutionScale);
        cvars::draw_resolution_scale_y = int32_t(s_resolutionScale);
        cvars::texture_cache_memory_limit_render_to_texture = 64;
        // Fracture binds textures whose fetch constants have the "invalid"
        // type: Xenia skipped them (and logged a warning per draw, hundreds of
        // thousands a session). Xenia Canary now uses them by default.
        cvars::gpu_allow_invalid_fetch_constants = (GAME_FNC || GAME_DS || GAME_FR);
        // EDRAM emulation: render targets (Xenia's default on NVIDIA/AMD) or
        // rasterizer-ordered views, which need no render target copies.
#if VBFA_HAVE_D3D12
        cvars::render_target_path_d3d12 = vbfa::options::Rov() ? "rov" : "";
        if (const char* path = std::getenv("VBFA_RENDER_PATH"))
            cvars::render_target_path_d3d12 = path;
#endif
        // V-Sync option: no tearing (otherwise frames are shown at once, for VRR).
#if VBFA_HAVE_D3D12
        cvars::d3d12_allow_variable_refresh_rate_and_tearing = !vbfa::options::Vsync();
#endif
        cvars::vulkan_allow_present_mode_immediate = !vbfa::options::Vsync();
        // Widescreen: the 16:9 frame is shown stretched across the wider screen
        // (with the game's view widened to match), so render more columns to keep
        // it sharp: X scale = Y scale x how much wider than 16:9 the screen is.
        if (float wide = ScreenAspect() / (16.0f / 9.0f); vbfa::options::Widescreen() && wide > 1.01f)
        {
            int x = int(std::ceil(float(s_resolutionScale) * wide - 0.1f));
            cvars::draw_resolution_scale_x = std::clamp(x, int(s_resolutionScale), 6);
            char text[128];
            std::snprintf(text, sizeof(text), "Renderer: widescreen %.2f:1 - rendering at %dx%d", ScreenAspect(),
                          1280 * cvars::draw_resolution_scale_x, 720 * cvars::draw_resolution_scale_y);
            vbfa::renderer_host::Log(text);
        }
        // Texture memory: Xenia's defaults (384 MB soft, 768 MB hard) are for 720p;
        // at 1440p / 4K the render-to-texture targets grow with the scale squared
        // and textures got destroyed while still being drawn (surfaces flashing
        // black). Up to 2 GB soft / 4 GB hard, but within about half of the
        // card's video memory, so a 4 GB card doesn't spill into system memory
        // (which shows up as stutter).
        {
            gpu_info::Info gpu = gpu_info::Query();
            uint32_t soft, hard;
            gpu_info::TextureCacheLimits(gpu, cvars::draw_resolution_scale_x, cvars::draw_resolution_scale_y,
                                         uint32_t(cvars::texture_cache_memory_limit_render_to_texture), soft, hard);
            cvars::texture_cache_memory_limit_soft = soft;
            cvars::texture_cache_memory_limit_hard = hard;
            char text[256];
            std::snprintf(text, sizeof(text),
                          "Renderer: %s, %llu MB video memory (%llu MB available to the game); texture cache %u / %u MB",
                          gpu.found ? gpu.name.c_str() : "graphics card unknown", (unsigned long long)gpu.dedicatedMB,
                          (unsigned long long)gpu.budgetMB, soft, hard);
            vbfa::renderer_host::Log(text);
        }
        if (const char* level = std::getenv("VBFA_GPU_LOG_LEVEL"))
            cvars::log_level = std::atoi(level);
        xe::InitializeLogging("xenia_gpu");
        // VBFA_CVARS="name=value;name=value": any of Xenia's settings, for testing
        // (values as in a Xenia config file: true, 2, "text").
        if (const char* list = std::getenv("VBFA_CVARS"))
        {
            std::string toml(list);
            for (auto& ch : toml)
                if (ch == ';')
                    ch = '\n';
            try
            {
                std::istringstream in(toml);
                auto table = cpptoml::parser(in).parse();
                for (auto& [name, value] : *table)
                {
                    auto it = cvar::ConfigVars ? cvar::ConfigVars->find(name) : decltype(cvar::ConfigVars->end()){};
                    if (cvar::ConfigVars && it != cvar::ConfigVars->end())
                    {
                        it->second->LoadConfigValue(value);
                        vbfa::renderer_host::Log(("VBFA_CVARS: " + name + " = " + it->second->config_value()).c_str());
                    }
                    else
                        vbfa::renderer_host::Log(("VBFA_CVARS: no setting called " + name).c_str());
                }
            }
            catch (const std::exception& e)
            {
                vbfa::renderer_host::Log((std::string("VBFA_CVARS: couldn't read it: ") + e.what()).c_str());
            }
        }

        uint8_t* physical = renderer_host::PhysicalHostView();
        if (!physical)
            return false;
        s_memory = std::make_unique<xe::Memory>(membase, physical);
        renderer_host::SetPhysicalWriteCallback(OnPhysicalWrite);
#if GAME_DS
        // Fracture's final scene pass (MultiGradeFinalScenePass: the 1280x720
        // scene, bloom and colour grading drawn to the frame, from an F9 trace);
        // the draws after it in a frame are the HUD and menus, kept 16:9 in the
        // middle of a wider screen. No border rectangles here. Film grain stays
        // at 100% (the film_grain option is off for Fracture), so its
        // constant isn't touched.
        xe::gpu::vbfa_grain_ps_hash = 0x029708117BD45251ull;
        xe::gpu::vbfa_border_ps_hash = 1;   // (none)
#endif
#if GAME_FR
        // Fracture's final composite (F9 trace in play, 2026-12-05): the opaque
        // full-screen pass that combines the 1280x720 scene, the bloom and the
        // colour-grading lookup into the frame. The draws after it in a frame
        // are the HUD (the reload reticle first), kept 16:9 in the middle of a
        // wider screen by "HUD in the middle". No border rectangles. VBFA_GRAIN_PS
        // below still overrides it for testing.
        xe::gpu::vbfa_grain_ps_hash = 0x06E3D217F7E3183Cull;
        xe::gpu::vbfa_border_ps_hash = 1;
#endif
        // Diagnostics: VBFA_SKIP_SHADER=<hash> never draws that shader (as the
        // Shift+F9 pass probe does one at a time), e.g. to see behind a layer.
        if (const char* v = std::getenv("VBFA_SKIP_SHADER"))
            xe::gpu::vbfa_skip_shader = std::strtoull(v, nullptr, 16);
        // Diagnostics: which shader / constant the film grain slider scales.
        if (const char* v = std::getenv("VBFA_GRAIN_PS"))
            xe::gpu::vbfa_grain_ps_hash = std::strtoull(v, nullptr, 16);
        if (const char* v = std::getenv("VBFA_GRAIN_CONST"))   // "<constant><component>", e.g. 14x
        {
            uint32_t c = uint32_t(std::atoi(v));
            const char* comp = v;
            while (*comp >= '0' && *comp <= '9')
                comp++;
            uint32_t k = *comp == 'y' ? 1 : *comp == 'z' ? 2 : *comp == 'w' ? 3 : 0;
            xe::gpu::vbfa_grain_const = (256 + c) * 4 + k;
        }
        xe::gpu::vbfa_film_grain = float(options::FilmGrain()) / 100.0f;
        xe::gpu::vbfa_force_aniso = options::AnisotropicFiltering();
#if VBFA_HAVE_D3D12
        xe::gpu::d3d12::vbfa_async_pipelines = options::AsyncShaders();
        xe::gpu::d3d12::vbfa_refresh_memory_every_frame = options::RefreshGpuMemory();
        // Render-to-texture results the CPU reads (Fracture recolours
        // fighters' clothing on the GPU, then reads it): read back into guest
        // memory. VBFA_READBACK_RESOLVE=0/1 overrides.
        {
            // Fracture turns it on only while it recolours kit (fnc_game.cpp):
            // reading every resolve back corrupted game memory now and then.
            int readback = 0;
            if (const char* v = std::getenv("VBFA_READBACK_RESOLVE"))
                readback = std::atoi(v);
            xe::gpu::d3d12::vbfa_readback_resolve = readback;
        }
        // Occlusion queries: Xenia answers them with a fixed sample count.
        // VBFA_OCCLUSION_SAMPLES=<n> sets it (diagnostics: the Fracture camera).
        if (const char* v = std::getenv("VBFA_OCCLUSION_SAMPLES"))
            cvars::query_occlusion_fake_sample_count = std::atoi(v);
        // Fracture's camera decides where to go from occlusion queries (how
        // much of each fighter it can see): with a fixed answer it swung out to
        // the crowd near the ropes. They're measured on the host GPU instead
        // (D3D12; VBFA_REAL_OCCLUSION=0/1 overrides).
        // Fracture's shadow maps are 24-bit float depth: converted from the
        // host's 32-bit depth only at resolve time, characters' self-shadowing
        // flickered (worse with resolution scaling). Rounded to the guest's
        // precision in the pixel shaders instead. VBFA_DEPTH24_PS=0/1 overrides.
        {
            // (Fight Night and Dark Sector; Fracture uses Xenia's default - these
            // settings were copied over from Fight Night.)
            bool ps = GAME_FNC || GAME_DS;
            if (const char* v = std::getenv("VBFA_DEPTH24_PS"))
                ps = std::atoi(v) != 0;
            cvars::depth_float24_convert_in_pixel_shader = ps;
            // Rounding to nearest (VBFA_DEPTH24_ROUND=1) eased the last flicker
            // on necks at 4K but broke the camera again (its visibility checks
            // came back 0 more often): truncated, as Xenia does by default.
            bool round = false;
            if (const char* v = std::getenv("VBFA_DEPTH24_ROUND"))
                round = std::atoi(v) != 0;
            cvars::depth_float24_round = round;
        }
        // As FNC Reborn (another Fracture port) sets it: Fracture's 2x MSAA
        // emulated with 4x samples rather than the host's own 2x pattern.
        // VBFA_NATIVE_2X_MSAA=0/1 overrides.
        if (GAME_FNC || GAME_DS)   // Fracture: Xenia's default
            cvars::native_2x_msaa = false;
        xe::gpu::vbfa_rt_no_edram_wrap = GAME_FNC || GAME_DS;   // Fracture: Xenia's default
        if (const char* v = std::getenv("VBFA_RT_NO_EDRAM_WRAP"))
            xe::gpu::vbfa_rt_no_edram_wrap = std::atoi(v) != 0;
        if (const char* v = std::getenv("VBFA_NATIVE_2X_MSAA"))
            cvars::native_2x_msaa = std::atoi(v) != 0;
        // Not Fracture: it uses Xenia's fixed answer, as Xenia does (the setting
        // had been copied from Fight Night, whose camera needs it).
        xe::gpu::vbfa_real_occlusion = GAME_FNC || GAME_DS;
        if (const char* v = std::getenv("VBFA_REAL_OCCLUSION"))
            xe::gpu::vbfa_real_occlusion = std::atoi(v);
        // Skipping render target copies back to an unchanged target: right for
        // WET, but in Conan, with resolution scaling, it now and then shows a
        // stale (black) frame - about once a second.
        xe::gpu::vbfa_rt_copy_skip = GAME_WET;
        xe::gpu::d3d12::vbfa_brightness = options::Brightness();
        xe::gpu::d3d12::vbfa_contrast = options::Contrast();
        xe::gpu::d3d12::vbfa_gamma = options::Gamma();
        xe::gpu::d3d12::vbfa_saturation = options::Saturation();
        xe::gpu::d3d12::vbfa_screen_filter = options::ScreenFilter();
        xe::gpu::d3d12::vbfa_screen_filter_strength = options::ScreenFilterStrength();
        xe::gpu::d3d12::vbfa_preload_pipelines = options::ShaderPreload();
#endif
        xe::gpu::vbfa_gpu_progress = renderer_host::GpuProgress;
        xe::gpu::vbfa_log_hook = [](const char* text) { renderer_host::Log(text); };
        xe::gpu::vbfa_register_sync_hook = [] { renderer_host::RequestRegisterSync(); };
        s_processor = std::make_unique<xe::cpu::Processor>(s_memory.get());
        s_kernel = std::make_unique<xe::kernel::KernelState>(titleId);
        xe::ui::WindowedAppContext* appContext = nullptr;
#if XE_PLATFORM_WIN32
        if (!std::getenv("VBFA_HEADLESS"))
        {
            s_window = new GameWindow();
            if (s_window->Open())
                appContext = s_window->app.get();
            else
                renderer_host::Log("Renderer: could not open the game window; running without one");
        }
#endif
        // VBFA_GPU=d3d12 | vulkan. Direct3D 12 is Xenia's most complete backend and
        // the default on Windows; Vulkan is the fallback (and the only one on Linux).
        std::string want = std::getenv("VBFA_GPU") ? std::getenv("VBFA_GPU") : "";
        for (auto& ch : want) ch = char(std::tolower((unsigned char)ch));
        xe::X_STATUS status = xe::X_STATUS(0xC0000001);
#if VBFA_HAVE_D3D12
        if (want != "vulkan")
        {
            s_backend = "Direct3D 12";
            s_graphics = std::make_unique<xe::gpu::d3d12::D3D12GraphicsSystem>();
            status = s_graphics->Setup(s_processor.get(), s_kernel.get(), appContext, true);
            if (XFAILED(status))
            {
                renderer_host::Log("Renderer: Direct3D 12 initialisation failed (see xenia_gpu.log); trying Vulkan");
                s_graphics.reset();
            }
        }
#endif
        if (!s_graphics)
        {
            s_backend = "Vulkan";
            s_graphics = std::make_unique<xe::gpu::vulkan::VulkanGraphicsSystem>();
            status = s_graphics->Setup(s_processor.get(), s_kernel.get(), appContext, true);
        }
        if (XFAILED(status))
        {
            renderer_host::Log("Renderer: Vulkan initialisation failed (see xenia_gpu.log); using the stand-in GPU");
            s_graphics.reset();
            return false;
        }
#if XE_PLATFORM_WIN32
        if (appContext && s_graphics->presenter())
        {
            appContext->CallInUIThreadSynchronous([] {
                s_window->window->SetPresenter(s_graphics->presenter());
                SetUpOverlay();
            });
            renderer_host::StartThread(&GameWindow::RepaintThread, s_window, "Repaint");
        }
#endif
        s_running = true;
        char text[160];
        std::snprintf(text, sizeof(text), "Renderer: Xenia GPU emulation on %s started (%s)", s_backend, s_graphics->name().c_str());
        renderer_host::Log(text);
        // Shader / pipeline cache: everything the game has used is saved and, on
        // later runs, rebuilt before the first frame instead of when first drawn.
        if (!s_shaderCacheRoot.empty())
        {
            auto started = std::chrono::steady_clock::now();
            s_graphics->InitializeShaderStorage(std::filesystem::path(s_shaderCacheRoot), titleId, true);
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            bool background = false;
#if VBFA_HAVE_D3D12
            background = xe::gpu::d3d12::vbfa_async_pipelines && !xe::gpu::d3d12::vbfa_preload_pipelines;
#endif
            std::snprintf(text, sizeof(text), "Renderer: shader cache in %s loaded in %.1f s%s", s_shaderCacheRoot.c_str(), seconds,
                          background ? " (pipelines finish building in the background: see xenia_gpu.log)" : "");
            renderer_host::Log(text);
        }
        // Guest output snapshots are for testing only: one every 5 s, written next to
        // the exe, filled players' drives (several GB). VBFA_SNAPSHOTS=1 turns on the
        // first 2 minutes' worth, VBFA_DUMP_FRAMES=<folder> dumps continuously.
        if (std::getenv("VBFA_SNAPSHOTS") || std::getenv("VBFA_DUMP_FRAMES"))
            renderer_host::StartThread(DumpThread, nullptr, "Frame dump");
        return true;
    }

    void SetInterruptCallback(uint32_t callback, uint32_t userData)
    {
        if (s_graphics)
            s_graphics->SetInterruptCallback(callback, userData);
    }

    void InitializeRingBuffer(uint32_t physicalAddress, uint32_t sizeLog2)
    {
        if (s_graphics)
            s_graphics->InitializeRingBuffer(physicalAddress, sizeLog2);
    }

    void EnableReadPointerWriteBack(uint32_t physicalAddress, uint32_t blockSizeLog2)
    {
        if (s_graphics)
            s_graphics->EnableReadPointerWriteBack(physicalAddress, blockSizeLog2);
    }

    void UpdateWritePointer(uint32_t value)
    {
        if (s_graphics)
        {
            if (std::getenv("VBFA_GPU_INVALIDATE_ALL"))   // diagnostic: bypass write watches
                OnPhysicalWrite(0, 0x20000000);
            // VBFA_DRAW_TRACE_AT=<seconds>: trace two frames' draws at that time.
            static const double traceAt = [] {
                const char* v = std::getenv("VBFA_DRAW_TRACE_AT");
                return v ? std::atof(v) : -1.0;
            }();
            static const auto t0 = std::chrono::steady_clock::now();
            static bool traced = false;
            if (traceAt >= 0 && !traced &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= traceAt)
            {
                traced = true;
                RequestDrawTrace(2);
            }
            static const double probeAt = [] {
                const char* v = std::getenv("VBFA_PASS_PROBE_AT");
                return v ? std::atof(v) : -1.0;
            }();
            static bool probed = false;
            if (probeAt >= 0 && !probed &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= probeAt)
            {
                probed = true;
                os::StartThread(PassProbeThread, nullptr, 1 << 20);
            }
            s_graphics->command_processor()->UpdateWritePointer(value);
        }
    }

    void WriteRegister(uint32_t index, uint32_t value)
    {
        if (!s_graphics || index >= xe::gpu::RegisterFile::kRegisterCount)
            return;
        auto& regs = *s_graphics->register_file();
        regs.values[index] = value;
        // Scratch registers written by the CPU are written back like the CP's own.
        if (index >= xe::gpu::XE_GPU_REG_SCRATCH_REG0 && index <= xe::gpu::XE_GPU_REG_SCRATCH_REG7)
        {
            uint32_t n = index - xe::gpu::XE_GPU_REG_SCRATCH_REG0;
            if ((1u << n) & regs.values[xe::gpu::XE_GPU_REG_SCRATCH_UMSK])
                xe::store_and_swap<uint32_t>(
                    s_memory->TranslatePhysical(regs.values[xe::gpu::XE_GPU_REG_SCRATCH_ADDR] + n * 4), value);
        }
    }

    void SetVsync(bool on)
    {
        // Read when the swap chain is made.
#if VBFA_HAVE_D3D12
        cvars::d3d12_allow_variable_refresh_rate_and_tearing = !on;
#endif
        cvars::vulkan_allow_present_mode_immediate = !on;
#if XE_PLATFORM_WIN32
        if (!s_running || !s_window || !s_window->app)
            return;
        // Never while painting (the F1 menu calls this from inside a paint).
        s_window->app->CallInUIThreadDeferred([on] {
            if (!s_graphics || !s_window->window || !s_graphics->presenter())
                return;
            s_window->window->SetPresenter(nullptr);
            s_window->window->SetPresenter(s_graphics->presenter());
            renderer_host::Log(on ? "V-Sync: on, the swap chain was made again (no tearing)"
                                  : "V-Sync: off, the swap chain was made again (frames shown at once)");
        });
#endif
    }

    void SetVsyncRate(double hz)
    {
        if (hz < 1)
            hz = 1;
        xe::gpu::vbfa_vsync_hz = uint32_t(hz + 0.5);
        xe::gpu::vbfa_vsync_period_ns = int64_t(1e9 / hz);
        // One present per vblank (above 30 FPS): a late frame goes out at once
        // instead of waiting a whole extra vblank. VBFA_NO_ADAPTIVE_VBLANK=1 turns it off.
        static const bool off = std::getenv("VBFA_NO_ADAPTIVE_VBLANK") != nullptr;
        // WET only: tuned for one vblank per frame (Conan waits for two).
        xe::gpu::vbfa_adaptive_vblank = GAME_WET && !off && vbfa::options::Fps() > 30;
    }

    void SetResolveReadback(bool on)
    {
#if VBFA_HAVE_D3D12
        static const bool forced = std::getenv("VBFA_READBACK_RESOLVE") != nullptr;
        if (!forced)
            xe::gpu::d3d12::vbfa_readback_resolve = on ? 1 : 0;
#endif
    }

    uint32_t EarlyVblanks() { return xe::gpu::vbfa_early_vblanks.load(std::memory_order_relaxed); }

    void SetPresentInterval(uint32_t n, double displayHz)
    {
        xe::ui::vbfa_display_period_ns = displayHz > 0 ? int64_t(1e9 / displayHz) : 0;
        if (xe::ui::vbfa_present_interval.exchange(n) == n)
            return;
        char text[128];
        if (n)
            std::snprintf(text, sizeof(text), "Frame pacing: each frame shown for exactly %u refreshes of the display", n);
        else
            std::snprintf(text, sizeof(text), "Frame pacing: frames presented as soon as they are ready");
        vbfa::renderer_host::Log(text);
    }

    bool PacingBins(int what, uint32_t bins[64])
    {
        auto& src = what == 2 ? xe::ui::vbfa_shown_refreshes : what ? xe::gpu::vbfa_flip_interval_ms : xe::gpu::vbfa_swap_interval_ms;
        for (int i = 0; i < 64; i++)
            bins[i] = src[i].load(std::memory_order_relaxed);
        return true;
    }

    bool VideoMemory(uint64_t& usedMB, uint64_t& budgetMB, uint64_t& systemMB, uint64_t& privateMB)
    {
        systemMB = privateMB = 0;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
            privateMB = pmc.PrivateUsage >> 20;
        static IDXGIAdapter3* adapter = [] {
            IDXGIAdapter3* a3 = nullptr;
            if (IDXGIAdapter1* a = gpu_info::HighPerformanceAdapter())
            {
                a->QueryInterface(IID_PPV_ARGS(&a3));
                a->Release();
            }
            return a3;
        }();
        DXGI_QUERY_VIDEO_MEMORY_INFO memory;
        if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
        {
            usedMB = memory.CurrentUsage >> 20;
            budgetMB = memory.Budget >> 20;
            DXGI_QUERY_VIDEO_MEMORY_INFO system;
            if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system)))
                systemMB = system.CurrentUsage >> 20;
            return true;
        }
#endif
        return false;
    }

    bool GpuTimes(uint64_t us[8], uint64_t& frames)
    {
        frames = xe::gpu::vbfa_gpu_frames.load(std::memory_order_relaxed);
        for (int i = 0; i < 8; i++)
            us[i] = xe::gpu::vbfa_gpu_time_us[i].load(std::memory_order_relaxed);
        return frames != 0;
    }

    void SetResolutionScale(uint32_t scale) { s_resolutionScale = std::clamp<uint32_t>(scale, 1, 3); }

    static std::atomic<uint64_t> s_gameplayViewNs{ 0 };
    void NoteGameplayView() { s_gameplayViewNs.store(vbfa::os::MonotonicNs(), std::memory_order_relaxed); }

    float DisplayAspect()
    {
        constexpr float k169 = 16.0f / 9.0f;
        uint32_t w = 1280, h = 720;
#if GAME_CONAN || GAME_DS || GAME_FR
        // Only gameplay (frames where the game's 3D camera was set up) fills the
        // wider screen; menus and movies stay 16:9.
        bool gameplay = vbfa::os::MonotonicNs() - s_gameplayViewNs.load(std::memory_order_relaxed) < 300000000ull;
        {
            // Diagnostics (sprint warp): when the wider view turns on and off.
            static std::atomic<int> s_last{ -1 }, s_changes{ 0 };
            if (s_last.exchange(gameplay) != int(gameplay) && s_changes.fetch_add(1) < 60)
                vbfa::renderer_host::Log(gameplay ? "Widescreen: gameplay view on" : "Widescreen: gameplay view off");
        }
#else
        constexpr bool gameplay = true;
#endif
#if XE_PLATFORM_WIN32
        if (gameplay && vbfa::options::Widescreen() && s_window && s_window->window)
        {
            uint32_t ww = s_window->window->GetActualPhysicalWidth(), wh = s_window->window->GetActualPhysicalHeight();
            if (ww && wh && float(ww) / float(wh) > k169 + 0.01f)
            {
                w = ww;
                h = wh;
                if (float(w) / float(h) > 4.0f)
                    w = h * 4;   // wider than 36:9 isn't worth it
            }
        }
#endif
        xe::gpu::vbfa_display_aspect_x.store(w, std::memory_order_relaxed);
        xe::gpu::vbfa_display_aspect_y.store(h, std::memory_order_relaxed);
        // The HUD (drawn after the final composite) stays 16:9 in the middle.
        xe::gpu::vbfa_hud_squeeze.store(vbfa::options::WidescreenHud() ? (16.0f / 9.0f) * float(h) / float(w) : 1.0f,
                                       std::memory_order_relaxed);
        xe::gpu::vbfa_hide_borders.store(vbfa::options::HideBorders(), std::memory_order_relaxed);
        return float(w) / float(h);
    }

    void ToggleFullscreen()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_window->window)
            s_window->app->CallInUIThreadDeferred([] {
                bool on = !s_window->window->IsFullscreen();
                s_window->window->SetFullscreen(on);
                options::SetFullscreen(on);
            });
#endif
    }

    void SetCursorHidden(bool hidden)
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_window->window)
            s_window->app->CallInUIThread([hidden] {
                s_window->window->SetCursorVisibility(hidden ? xe::ui::Window::CursorVisibility::kHidden
                                                             : xe::ui::Window::CursorVisibility::kVisible);
            });
#endif
    }

    void RequestPassProbe()
    {
        static std::atomic<bool> s_probing{ false };
        if (!s_graphics || s_probing.exchange(true))
            return;
        vbfa::renderer_host::Log("Renderer: Shift+F9 - pass probe (skipping each shader in turn)");
        os::StartThread([](void*) {
            PassProbeThread(nullptr);
            s_probing = false;
        }, nullptr, 1 << 20);
    }

    void RequestBurstCapture()
    {
        if (!s_graphics || s_burstRunning.exchange(true))
            return;
        vbfa::renderer_host::Log("Renderer: F8 - capturing frames (VBFA_BURST_FRAMES, default 48)");
        vbfa::renderer_host::StartThread(BurstThread, nullptr, "Burst capture");
    }

    void RefreshOverlay()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_imgui)
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
#endif
    }

    // F12 / photo mode: the next presented frame as a PNG in screenshots\.
    std::atomic<bool> s_screenshotRunning{ false };

    void ScreenshotThread(void*)
    {
        auto* cp = s_graphics ? s_graphics->command_processor() : nullptr;
        xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
        xe::ui::RawImage img;
        bool ok = false;
        if (cp && presenter)
        {
            // A frame presented after the key press (the overlay isn't in it).
            uint32_t swap = cp->vbfa_swap_count();
            auto start = std::chrono::steady_clock::now();
            while (cp->vbfa_swap_count() == swap && std::chrono::steady_clock::now() - start < std::chrono::seconds(1))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ok = presenter->CaptureGuestOutput(img) && img.width;
        }
        if (ok)
        {
            std::error_code ec;
            std::filesystem::create_directories("screenshots", ec);
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            char name[96];
            std::strftime(name, sizeof(name), "screenshots/VBFA_%Y-%m-%d_%H-%M-%S", &tm);
            std::string path = name;
            for (int n = 2; std::filesystem::exists(path + ".png", ec); n++)
                path = std::string(name) + "_" + std::to_string(n);
            path += ".png";
            std::vector<uint8_t> rgb(size_t(img.width) * img.height * 3);
            for (uint32_t y = 0; y < img.height; y++)
                for (uint32_t x = 0; x < img.width; x++)
                    std::memcpy(&rgb[(size_t(y) * img.width + x) * 3], img.data.data() + y * img.stride + x * 4, 3);
            ok = stbi_write_png(path.c_str(), int(img.width), int(img.height), 3, rgb.data(), int(img.width) * 3) != 0;
            std::string shown = path;
            std::replace(shown.begin(), shown.end(), '/', '\\');
            vbfa::renderer_host::Log(((ok ? "Screenshot saved: " : "Screenshot failed: ") + shown).c_str());
            vbfa::photo::SetToast(ok ? "Screenshot saved: " + shown + " (" + std::to_string(img.width) + "x" +
                                          std::to_string(img.height) + ")"
                                    : "Couldn't save the screenshot");
        }
        else
            vbfa::photo::SetToast("Couldn't capture the screenshot");
        s_screenshotRunning = false;
    }

    // A test (VBFA_AUTOPRESS SHOT): the window as it shows, menus included, at half size
    // to screenshots\window_<n>.png.
    void WindowPictureThread(void*)
    {
#ifdef _WIN32
        static int s_count = 0;
        HWND hwnd = s_windowHwnd;
        RECT rc{};
        if (!hwnd || !GetClientRect(hwnd, &rc) || rc.right < 2 || rc.bottom < 2)
            return;
        const int w = rc.right, h = rc.bottom;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC screen = GetDC(hwnd), mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        bool ok = PrintWindow(hwnd, mem, 1 | 2) && bits;   // PW_CLIENTONLY | PW_RENDERFULLCONTENT
        GdiFlush();
        if (ok)
        {
            const uint8_t* p = static_cast<const uint8_t*>(bits);
            static const bool full = std::getenv("VBFA_SHOT_FULL") != nullptr;   // large windows at their own size too
            const int step = w > 1600 && !full ? 2 : 1, ow = w / step, oh = h / step;
            std::vector<uint8_t> rgb(size_t(ow) * oh * 3);
            for (int y = 0; y < oh; y++)
                for (int x = 0; x < ow; x++)
                    for (int c = 0; c < 3; c++)
                    {
                        int sum = 0;
                        for (int j = 0; j < step; j++)
                            for (int i = 0; i < step; i++)
                                sum += p[(size_t(y * step + j) * w + x * step + i) * 4 + (2 - c)];
                        rgb[(size_t(y) * ow + x) * 3 + c] = uint8_t(sum / (step * step));
                    }
            std::error_code ec;
            std::filesystem::create_directories("screenshots", ec);
            const std::string path = "screenshots/window_" + std::to_string(++s_count) + ".png";
            ok = stbi_write_png(path.c_str(), ow, oh, 3, rgb.data(), ow * 3) != 0;
            vbfa::renderer_host::Log(((ok ? "Window picture: " : "Window picture failed: ") + path).c_str());
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(hwnd, screen);
#endif
    }

    void SaveWindowPicture() { vbfa::renderer_host::StartThread(WindowPictureThread, nullptr, "Window picture"); }

    void SaveScreenshot()
    {
        if (!s_graphics || s_screenshotRunning.exchange(true))
            return;
        vbfa::renderer_host::StartThread(ScreenshotThread, nullptr, "Screenshot");
    }

    void SetQuitHold(float progress)
    {
#if XE_PLATFORM_WIN32
        float was = s_quitHold.exchange(progress);
        if (was < 0 && progress >= 0 && s_window && s_window->app && s_imgui)
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
#else
        (void)progress;
#endif
    }

    void AchievementUnlocked()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_imgui)
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
#endif
    }

    void ToggleOverlay()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_imgui && !vbfa::textentry::Active())
        {
            s_overlayOpen = !s_overlayOpen;
            vbfa::renderer_host::Log(s_overlayOpen ? "F1 menu opened" : "F1 menu closed");
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
        }
#endif
    }

    bool OverlayOpen()
    {
#if XE_PLATFORM_WIN32
        return s_overlayOpen || vbfa::textentry::Active();
#else
        return false;
#endif
    }

    void RequestDrawTrace(int frames)
    {
        xe::gpu::vbfa_draw_trace_frames = frames;
    }

    void RecheckTextures()
    {
        xe::gpu::vbfa_texture_recheck = true;
        xe::gpu::vbfa_texture_hd_refresh = true;
    }

    void RequestTextureDump()
    {
        xe::gpu::vbfa_texture_dump_frames = 2;
    }

    uint32_t ReadRegister(uint32_t index)
    {
        if (!s_graphics || index >= xe::gpu::RegisterFile::kRegisterCount)
            return 0;
        return s_graphics->register_file()->values[index];
    }
}
