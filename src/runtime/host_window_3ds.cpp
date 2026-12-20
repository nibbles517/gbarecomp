// host_window_3ds.cpp — Nintendo 3DS HostWindow backend (libctru).
//
// Video: the software scanline picture (RGB888, the android-legacy path) is
// scaled with nearest-neighbour sampling straight into the top-screen
// framebuffer. The 3DS framebuffer is column-major and rotated: pixel (x, y)
// of the 400x240 screen lives at ((x * 240) + (239 - y)) * 3, stored B,G,R.
// The default fit scales 240x160 by 1.5 to 360x240; adaptive views up to
// 266x160 fill the full 400x240 screen.
//
// Audio: NDSP channel 0, stereo PCM16 at the DSP's native ~32728 Hz. Guest
// blocks arrive at varying rates (32768/65536/262144 Hz...), so they are
// linearly resampled into a ring of wave buffers. Requires a dumped
// sdmc:/3ds/dspfirm.cdc; without it the game runs silent.
//
// Input: buttons map to KEYINPUT (active low). ZR = fast-forward.
// The HOME menu / power-off path is driven by aptMainLoop().

#include "host_window.h"
#include "host_overlay.h"

#include <3ds.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace gbarecomp {
namespace {

constexpr int kScreenW = 400;
constexpr int kScreenH = 240;
constexpr double kDspRate = 32728.0;  // SYSCLOCK_ARM11 / (16 * 512) approx
constexpr int kWaveFrames = 1024;     // stereo frames per wave buffer
constexpr int kWaveCount = 6;

struct Backend {
    int base_w = 240, base_h = 160;
    // Scaled placement on the top screen and nearest-neighbour source maps.
    int dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;
    std::vector<uint16_t> src_x, src_y;
    int clears_left = 2;  // both framebuffers need their borders cleared

    // Audio
    bool audio_ok = false;
    bool audio_enabled = true;
    int volume = 100;
    ndspWaveBuf waves[kWaveCount]{};
    int16_t* wave_mem = nullptr;
    int fill_wave = 0;      // wave buffer currently being filled
    int fill_frames = 0;    // frames written into it so far
    double phase = 0.0;     // resampler position between prev and next input
    int16_t prev_l = 0, prev_r = 0;
    uint32_t last_rate = 0;

    bool fps_readout = false;
    u64 fps_tick = 0;
    int fps_frames = 0;
    bool foreground = true;
};

Backend* backend(void* p) { return static_cast<Backend*>(p); }

std::atomic<bool> g_settings_menu_requested{false};

void layout(Backend& b) {
    // Largest scale that fits the 400x240 top screen, keeping aspect ratio.
    const double sx = double(kScreenW) / b.base_w;
    const double sy = double(kScreenH) / b.base_h;
    const double s = std::min(sx, sy);
    b.dst_w = std::min(kScreenW, int(b.base_w * s + 0.5));
    b.dst_h = std::min(kScreenH, int(b.base_h * s + 0.5));
    b.dst_x = (kScreenW - b.dst_w) / 2;
    b.dst_y = (kScreenH - b.dst_h) / 2;
    b.src_x.resize(size_t(b.dst_w));
    b.src_y.resize(size_t(b.dst_h));
    for (int x = 0; x < b.dst_w; ++x) b.src_x[size_t(x)] = uint16_t(x * b.base_w / b.dst_w);
    for (int y = 0; y < b.dst_h; ++y) b.src_y[size_t(y)] = uint16_t(y * b.base_h / b.dst_h);
    b.clears_left = 2;
}

void audio_open(Backend& b) {
    if (R_FAILED(ndspInit())) {
        std::printf("audio: ndspInit failed (dump dspfirm.cdc); running silent\n");
        return;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, float(kDspRate));
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = {1.0f, 1.0f};
    ndspChnSetMix(0, mix);
    const size_t bytes = size_t(kWaveFrames) * 2 * sizeof(int16_t) * kWaveCount;
    b.wave_mem = static_cast<int16_t*>(linearAlloc(bytes));
    if (!b.wave_mem) {
        ndspExit();
        return;
    }
    std::memset(b.wave_mem, 0, bytes);
    for (int i = 0; i < kWaveCount; ++i) {
        b.waves[i] = {};
        b.waves[i].data_vaddr = b.wave_mem + size_t(i) * kWaveFrames * 2;
        b.waves[i].nsamples = kWaveFrames;
        b.waves[i].status = NDSP_WBUF_DONE;
    }
    b.audio_ok = true;
}

void audio_close(Backend& b) {
    if (!b.audio_ok) return;
    ndspChnReset(0);
    ndspExit();
    linearFree(b.wave_mem);
    b.wave_mem = nullptr;
    b.audio_ok = false;
}

// Append one output frame; queue the wave buffer once full. If the DSP has not
// finished with the next buffer yet (host running fast), drop the frame.
void audio_emit(Backend& b, int16_t l, int16_t r) {
    ndspWaveBuf& w = b.waves[b.fill_wave];
    if (b.fill_frames == 0 && w.status != NDSP_WBUF_DONE && w.status != NDSP_WBUF_FREE)
        return;
    int16_t* dst = static_cast<int16_t*>(const_cast<void*>(w.data_vaddr));
    dst[b.fill_frames * 2] = l;
    dst[b.fill_frames * 2 + 1] = r;
    if (++b.fill_frames == kWaveFrames) {
        DSP_FlushDataCache(dst, kWaveFrames * 2 * sizeof(int16_t));
        ndspChnWaveBufAdd(0, &w);
        b.fill_frames = 0;
        b.fill_wave = (b.fill_wave + 1) % kWaveCount;
    }
}

inline int16_t scale_sample(int32_t s, int volume) {
    s = s * volume / 100;
    return int16_t(std::clamp<int32_t>(s, -32768, 32767));
}

}  // namespace

HostWindow::HostWindow() = default;
HostWindow::~HostWindow() { close(); }

bool HostWindow::is_available() { return true; }

void HostWindow::report_graphics_error(const char* reason) {
    std::printf("[graphics] %s\n", reason ? reason : "Graphics are unavailable.");
}

bool HostWindow::open(int /*scale*/, int base_w, int base_h, const char* /*title*/,
                      const char* /*screen*/, bool /*linear_filter*/, bool /*sharp_filter*/,
                      bool /*resize_driven_view*/, bool /*freely_resizable_window*/,
                      int /*audio_rate*/) {
    if (open_) return true;
    auto* b = new Backend();
    b->base_w = base_w > 0 ? base_w : 240;
    b->base_h = base_h > 0 ? base_h : 160;
    // gfxInitDefault() may already have run (the 3DS main brings up a console
    // for diagnostics before the runtime starts); calling it twice is harmless
    // in libctru only if paired, so the entry point owns gfx init/exit.
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSet3D(false);
    layout(*b);
    audio_open(*b);
    b->fps_tick = svcGetSystemTick();
    impl_ = b;
    open_ = true;
    return true;
}

void HostWindow::close() {
    if (!impl_) return;
    auto* b = backend(impl_);
    audio_close(*b);
    delete b;
    impl_ = nullptr;
    open_ = false;
}

void HostWindow::set_title(const char*) {}

bool HostWindow::set_surface_size(int base_w, int base_h) {
    if (!impl_ || base_w <= 0 || base_h <= 0) return false;
    auto* b = backend(impl_);
    if (b->base_w == base_w && b->base_h == base_h) return true;
    b->base_w = base_w;
    b->base_h = base_h;
    layout(*b);
    return true;
}

bool HostWindow::drawable_size(int* width, int* height) const {
    if (width) *width = kScreenW;
    if (height) *height = kScreenH;
    return true;
}

bool HostWindow::hd_jobs_available() { return false; }
bool HostWindow::present_hd(const gba::GbaHighResolutionFrame::DrawFrame&) { return false; }
bool HostWindow::readback_hd(std::vector<uint8_t>&, unsigned&, unsigned&) { return false; }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
unsigned HostWindow::display_refresh() const { return 60; }
bool HostWindow::present_native(const std::shared_ptr<const gba::GbaNativeDrawFrame>&, unsigned,
                                const gba::GbaNativeDrawFrame*, unsigned, unsigned) {
    return false;
}
bool HostWindow::readback_native(const std::shared_ptr<const gba::GbaNativeDrawFrame>&,
                                 std::vector<uint8_t>&) {
    return false;
}
#endif

void HostWindow::present(const uint8_t* rgb888) { present(rgb888, 0, 0); }

void HostWindow::present(const uint8_t* rgb888, unsigned width, unsigned height) {
    if (!open_ || !impl_ || !rgb888) return;
    auto* b = backend(impl_);
    if (width && height && (int(width) != b->base_w || int(height) != b->base_h)) {
        b->base_w = int(width);
        b->base_h = int(height);
        layout(*b);
    }
    u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr);
    if (b->clears_left > 0) {
        std::memset(fb, 0, size_t(kScreenW) * kScreenH * 3);
        --b->clears_left;
    }
    const size_t src_stride = size_t(b->base_w) * 3;
    for (int x = 0; x < b->dst_w; ++x) {
        const uint8_t* src_col = rgb888 + size_t(b->src_x[size_t(x)]) * 3;
        // Column x of the screen; screen row y maps to (239 - y) within it.
        u8* col = fb + size_t(b->dst_x + x) * kScreenH * 3;
        for (int y = 0; y < b->dst_h; ++y) {
            const uint8_t* s = src_col + size_t(b->src_y[size_t(y)]) * src_stride;
            u8* d = col + size_t(kScreenH - 1 - (b->dst_y + y)) * 3;
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
        }
    }
    gfxFlushBuffers();
    gfxSwapBuffers();

    if (b->fps_readout) {
        ++b->fps_frames;
        const u64 now = svcGetSystemTick();
        if (now - b->fps_tick >= SYSCLOCK_ARM11) {
            std::printf("\x1b[1;1Hfps: %d   \n", b->fps_frames);
            b->fps_frames = 0;
            b->fps_tick = now;
        }
    }
}

void HostWindow::load_input_config(const char*, bool, int, const char*, const char*) {}
void HostWindow::set_fullscreen(int) {}
int HostWindow::fullscreen() const { return 1; }
void HostWindow::adjust_scale(int) {}
void HostWindow::set_volume(int pct) {
    if (impl_) backend(impl_)->volume = std::clamp(pct, 0, 100);
}
int HostWindow::volume() const { return impl_ ? backend(impl_)->volume : 100; }
int HostWindow::window_scale() const { return 1; }
void HostWindow::set_linear_filter(bool) {}
bool HostWindow::linear_filter() const { return false; }
void HostWindow::set_integer_scale(bool) {}
bool HostWindow::integer_scale() const { return false; }
void HostWindow::set_scanlines(bool, int) {}
bool HostWindow::scanlines() const { return false; }
int HostWindow::scanline_strength() const { return 35; }
bool HostWindow::saved_audio_enhanced(bool&) const { return false; }
void HostWindow::save_audio_enhanced(bool) {}
void HostWindow::set_audio_enabled(bool enabled) {
    if (impl_) backend(impl_)->audio_enabled = enabled;
}
bool HostWindow::audio_enabled() const { return impl_ && backend(impl_)->audio_enabled; }
void HostWindow::set_resize_driven_view(bool) {}
#if defined(GBARECOMP_RUNTIME_UI)
void HostWindow::set_runtime_ui(RecompRuntimeUi*) {}
#endif
void HostWindow::configure_touch(bool, std::uint32_t, int, bool) {}
void HostWindow::set_touch_config_dir(const char*) {}
bool HostWindow::touch_controls_available() const { return false; }
bool HostWindow::touch_pad_visible() const { return false; }
void HostWindow::set_touch_pad_visible(bool) {}
void HostWindow::set_view_margins(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {}
void HostWindow::set_host_overlay(void (*)(HostOverlay*)) {}
float HostWindow::px_per_mm() const { return 400.0f / 77.0f; }  // ~3.53" top screen
void HostWindow::set_presentation_anchor_top(bool) {}
void HostWindow::set_scene_presentation(bool, bool) {}
bool HostWindow::wait_for_foreground() { return false; }
void HostWindow::haptic_pulse(int, float) {}
void host_haptic_pulse(int, float) {}
void host_request_settings_menu() { g_settings_menu_requested = true; }
void HostWindow::set_fps_readout(bool on) {
    if (impl_) backend(impl_)->fps_readout = on;
}
bool HostWindow::fps_readout() const { return impl_ && backend(impl_)->fps_readout; }
bool HostWindow::assist_tools_enabled() const { return true; }
int HostWindow::fast_forward_multiplier() const { return 2; }

void HostWindow::push_audio_samples(const int16_t* samples, std::size_t count) {
    // Mono legacy path: duplicate into stereo at the DSP rate.
    if (!impl_ || !samples) return;
    auto* b = backend(impl_);
    if (!b->audio_ok || !b->audio_enabled) return;
    for (std::size_t i = 0; i < count; ++i) {
        const int16_t s = scale_sample(samples[i], b->volume);
        audio_emit(*b, s, s);
    }
}

void HostWindow::push_audio_block(const int16_t* samples, std::size_t count, uint32_t rate) {
    if (!impl_ || !samples || !count) return;
    std::vector<int16_t> stereo(count * 2);
    for (std::size_t i = 0; i < count; ++i) stereo[i * 2] = stereo[i * 2 + 1] = samples[i];
    push_audio_stereo_block(stereo.data(), count, rate);
}

void HostWindow::push_audio_stereo_block(const int16_t* samples, std::size_t count, uint32_t rate) {
    if (!impl_ || !samples || !count || !rate) return;
    auto* b = backend(impl_);
    if (!b->audio_ok || !b->audio_enabled) return;
    if (rate != b->last_rate) {
        b->last_rate = rate;
        b->phase = 0.0;
    }
    // Linear resampler: `phase` is the position of the next output frame
    // measured in input frames, relative to prev (0) and samples[i] (1).
    const double step = double(rate) / kDspRate;
    for (std::size_t i = 0; i < count; ++i) {
        const int16_t l = samples[i * 2], r = samples[i * 2 + 1];
        while (b->phase < 1.0) {
            const double t = b->phase;
            const int32_t ol = int32_t(b->prev_l + (l - b->prev_l) * t);
            const int32_t orr = int32_t(b->prev_r + (r - b->prev_r) * t);
            audio_emit(*b, scale_sample(ol, b->volume), scale_sample(orr, b->volume));
            b->phase += step;
        }
        b->phase -= 1.0;
        b->prev_l = l;
        b->prev_r = r;
    }
}

void HostWindow::reset_audio() {
    if (!impl_) return;
    auto* b = backend(impl_);
    if (!b->audio_ok) return;
    ndspChnWaveBufClear(0);
    for (auto& w : b->waves) w.status = NDSP_WBUF_DONE;
    b->fill_wave = 0;
    b->fill_frames = 0;
    b->phase = 0.0;
    b->prev_l = b->prev_r = 0;
}

void HostWindow::service_events() {}

HostWindow::Events HostWindow::pump() {
    Events ev{};
    if (!aptMainLoop()) {
        ev.quit = true;
        ev.terminating = true;
        return ev;
    }
    hidScanInput();
    const u32 held = hidKeysHeld();
    // KEYINPUT is active low: a cleared bit means pressed.
    uint16_t k = 0x03FF;
    auto press = [&](u32 mask, int bit) {
        if (held & mask) k &= uint16_t(~(1u << bit));
    };
    press(KEY_A, 0);
    press(KEY_B, 1);
    press(KEY_SELECT, 2);
    press(KEY_START, 3);
    press(KEY_RIGHT, 4);  // D-pad or Circle Pad
    press(KEY_LEFT, 5);
    press(KEY_UP, 6);
    press(KEY_DOWN, 7);
    press(KEY_R, 8);
    press(KEY_L, 9);
    ev.keyinput = k;
    ev.fast_forward = (held & KEY_ZR) != 0;
    if (g_settings_menu_requested.exchange(false)) ev.toggle_pause = true;
    return ev;
}

}  // namespace gbarecomp
