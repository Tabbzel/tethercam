#pragma once

#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>
#include <wil/com.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "engine.h"
#include "tethercam/image.h"

namespace tethercam::agent {

// Monochrome preview window for Tethercam Mono (Win32 + Direct2D + DirectWrite).
// The video fills the whole window with square corners. Branding, status and controls float on top
// of it and fade out after a few idle seconds; moving the mouse brings them back. While this window
// is visible the engine keeps the iPhone streaming.
class PreviewWindow {
public:
    PreviewWindow(HINSTANCE instance, Engine& engine);
    ~PreviewWindow();
    void Show();
    void Hide();
    bool Visible() const { return hwnd_ && IsWindowVisible(hwnd_); }
    // Sent by a second launch so the running tray agent brings its window to the front.
    static constexpr UINT kShowMessage = WM_APP + 10;

private:
    enum class Action { Lens, Flip, Mirror, Rotate, Quality, Cinematic, InstallApple };
    enum class Icon { None, Mirror, Rotate, Switch, ChevronDown, ChevronUp, Aperture };

    struct Button {
        D2D1_RECT_F rect{};
        Action action = Action::Lens;
        int camera_id = -1;
        std::wstring text;
        bool active = false;
        bool primary = false;
        Icon icon = Icon::None;
    };
    struct Anim {
        float hover = 0, press = 0, active = 0;
    };
    struct QualityRow {
        proto::Quality quality = proto::Quality::Auto;
        D2D1_RECT_F rect{};
        bool enabled = true;
        Anim anim;
    };
    struct OfflineLayout {
        float icon_top = 0;
        float eyebrow_top = 0;
        float title_top = 0;
        float body_top = 0;
        float button_top = 0;
        float steps_top = 0;
        bool has_button = false;
        bool has_steps = false;
    };

    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    void Tick();
    void Render();
    bool CreateDeviceResources();
    wil::com_ptr<IDWriteTextFormat> MakeFormat(const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight);
    void Layout(const Snapshot& s, float width, float height);
    void LayoutQualityPopup();
    void Click(float x, float y);
    void ToggleQuality();
    const Button* HitTest(float x, float y) const;
    const QualityRow* HitTestRow(float x, float y) const;
    bool InteractiveAt(float x, float y) const;
    static int Key(const Button& b) { return int(b.action) * 512 + b.camera_id + 2; }

    // Drawing helpers.
    void RenderVideo(bool live, float w, float h);
    void RenderScrims(float w, float h);
    void RenderHeader(const Snapshot& s, bool live, float width);
    void RenderDock(float k);
    void RenderQualityPopup();
    void RenderOffline(const Snapshot& s, float w, float h);
    void DrawButton(const Button& b);
    void DrawAperturePanel();
    void DrawIcon(Icon icon, float cx, float cy, D2D1_COLOR_F color);
    // Aperture slider (f-number × 100) under the mouse x, clamped to the phone's range.
    uint16_t ApertureFromX(float x) const;
    bool ApertureHit(float x, float y) const;
    void DrawCameraSketch(float cx, float top, D2D1_COLOR_F color);
    void DrawLivePill(const Snapshot& s, bool live);
    void DrawBatteryPill(const Snapshot& s, float w);
    void Text(const std::wstring& text, IDWriteTextFormat* fmt, D2D1_RECT_F rect, D2D1_COLOR_F color,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING, float spacing = 0.0f,
              bool wrap = false);
    float TextWidth(const std::wstring& text, IDWriteTextFormat* fmt, float spacing = 0.0f);

    HINSTANCE instance_;
    Engine& engine_;
    HWND hwnd_ = nullptr;

    wil::com_ptr<ID2D1Factory> d2d_;
    wil::com_ptr<IDWriteFactory> dwrite_;
    wil::com_ptr<ID2D1HwndRenderTarget> target_;
    wil::com_ptr<ID2D1Bitmap> video_;
    wil::com_ptr<ID2D1SolidColorBrush> brush_;
    wil::com_ptr<ID2D1StrokeStyle> round_stroke_;

    wil::com_ptr<IDWriteTextFormat> brand_font_, micro_font_, micro_bold_font_, status_font_, title_font_;
    wil::com_ptr<IDWriteTextFormat> body_font_, step_num_font_, step_font_, button_font_;
    wil::com_ptr<IDWriteTextFormat> button_caption_font_, button_value_font_, lens_font_, menu_font_;
    wil::com_ptr<IDWriteTextFormat> menu_header_font_, menu_note_font_, pill_font_, battery_font_;

    image::Nv12Frame frame_;
    std::vector<uint8_t> bgra_;
    uint32_t width_ = 0, height_ = 0;
    uint64_t seq_ = 0;
    uint64_t last_frame_ms_ = 0;
    bool video_dirty_ = false;

    std::vector<Button> buttons_;
    std::map<int, Anim> anims_;
    std::vector<QualityRow> quality_rows_;
    float mouse_x_ = -1, mouse_y_ = -1;
    int pressed_key_ = -1;
    uint64_t last_anim_ms_ = 0;
    uint64_t last_mouse_ms_ = 0;
    float chrome_ = 1;  // opacity of the floating interface over the video

    bool quality_open_ = false;
    float popup_alpha_ = 0;
    float dpi_scale_ = 1;
    int last_back_camera_ = -1;
    std::wstring title_;

    // Geometry computed in Layout().
    D2D1_RECT_F capsule_rect_{};
    D2D1_RECT_F quality_rect_{};
    D2D1_RECT_F popup_rect_{};
    D2D1_RECT_F store_rect_{};
    D2D1_RECT_F aperture_rect_{};
    float aperture_track_l_ = 0, aperture_track_r_ = 0;
    bool has_capsule_ = false;
    bool has_aperture_ = false;      // the aperture slider is on screen (Cinematic on and supported)
    bool aperture_drag_ = false;     // dragging the slider; the value is applied on release
    uint16_t aperture_drag_value_ = 0;
    OfflineLayout offline_;
};

}  // namespace tethercam::agent
