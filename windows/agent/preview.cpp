#include "preview.h"

#include <dwrite_1.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <format>
#include <initializer_list>
#include <utility>

namespace tethercam::agent {
namespace {

constexpr UINT_PTR kTimerId = 1;
constexpr uint64_t kStaleMs = 1000;
constexpr uint64_t kIdleHideMs = 3000;  // overlay interface fades out after this idle time while live

// Palette: black, white and neutral greys only.
D2D1_COLOR_F Gray(float v, float a = 1.0f) { return D2D1::ColorF(v, v, v, a); }

D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t,
                        a.a + (b.a - a.a) * t);
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

std::wstring QualityShort(proto::Quality q) {
    switch (q) {
    case proto::Quality::HD30: return L"1080p  ·  30 FPS";
    case proto::Quality::HD60: return L"1080p  ·  60 FPS";
    case proto::Quality::UHD30: return L"4K  ·  30 FPS";
    case proto::Quality::UHD60: return L"4K  ·  60 FPS";
    default: return L"Авто";
    }
}

std::wstring QualityButtonLabel(proto::Quality q) {
    switch (q) {
    case proto::Quality::HD30: return L"1080p · 30 FPS";
    case proto::Quality::HD60: return L"1080p · 60 FPS";
    case proto::Quality::UHD30: return L"4K · 30 FPS";
    case proto::Quality::UHD60: return L"4K · 60 FPS";
    default: return L"Авто";
    }
}

// Camera-app zoom name: ".5×", "1×", "5×" (the phone appends the factor to the label).
std::wstring LensText(const proto::Camera& c) {
    const std::wstring label = Widen(c.label);
    const auto space = label.find_last_of(L' ');
    std::wstring last = space == std::wstring::npos ? label : label.substr(space + 1);
    if (last.empty() || last.back() != L'×')
        last = c.lens == proto::Lens::UltraWide ? L"0.5×" : c.lens == proto::Lens::Telephoto ? L"2×" : L"1×";
    if (last.rfind(L"0.", 0) == 0) last = last.substr(1);
    return last;
}

// Numeric camera-app zoom from the lens label (".5×" → 0.5, "1×" → 1, "1.5×" → 1.5), used to order
// the lens pills from ultra wide to tele / zoom.
double ZoomFactor(const proto::Camera& c) {
    const std::wstring text = LensText(c);
    wchar_t* end = nullptr;
    const double zoom = std::wcstod(text.c_str(), &end);
    return end != text.c_str() && zoom > 0 ? zoom : 999;
}

struct OfflineCopy {
    const wchar_t* title;
    const wchar_t* body;
};

OfflineCopy CopyFor(shm::AgentStatus s) {
    switch (s) {
    case shm::AgentStatus::NoUsbmuxd:
        return {L"Установите Apple Devices",
                L"Он нужен для связи с iPhone по кабелю. Установите приложение из Microsoft Store и откройте его один раз."};
    case shm::AgentStatus::AppNotOpen:
        return {L"Откройте Tethercam на iPhone",
                L"Разблокируйте iPhone, откройте приложение Tethercam и оставьте его на экране. Без этого камера недоступна."};
    case shm::AgentStatus::PausedOnPhone:
        return {L"Камера на паузе",
                L"Верните приложение Tethercam на передний план. Камера работает, только пока приложение открыто."};
    case shm::AgentStatus::NoDevice:
        return {L"Подключите iPhone",
                L"Вставьте кабель USB-C в ноутбук и разблокируйте iPhone. Если появится запрос «Доверять этому компьютеру?», нажмите «Доверять»."};
    case shm::AgentStatus::Connected:
        return {L"Подключение…", L"Запускаем камеру iPhone."};
    default:
        return {L"Подключение…", L"Проверяем камеру iPhone."};
    }
}

bool NeedInstallButton(shm::AgentStatus s) { return s == shm::AgentStatus::NoUsbmuxd; }
bool NeedSteps(shm::AgentStatus s) { return s == shm::AgentStatus::NoDevice || s == shm::AgentStatus::AppNotOpen; }

std::vector<std::pair<std::wstring, std::wstring>> StepsFor(shm::AgentStatus s) {
    if (s == shm::AgentStatus::AppNotOpen)
        return {{L"01", L"Разблокируйте iPhone"}, {L"02", L"Откройте Tethercam"}, {L"03", L"Оставьте на экране"}};
    return {{L"01", L"Кабель USB-C"}, {L"02", L"Приложение Tethercam"}, {L"03", L"«Доверять» на iPhone"}};
}

std::wstring HeaderStatus(const Snapshot& s, bool live) {
    std::wstring out;
    switch (s.status) {
    case shm::AgentStatus::Streaming: out = live ? L"LIVE" : L"ПОДКЛЮЧЕНИЕ"; break;
    case shm::AgentStatus::Connected: out = L"ГОТОВ"; break;
    case shm::AgentStatus::AppNotOpen: out = L"ОЖИДАНИЕ"; break;
    case shm::AgentStatus::PausedOnPhone: out = L"ПАУЗА"; break;
    case shm::AgentStatus::NoUsbmuxd: out = L"НУЖЕН ДРАЙВЕР APPLE"; break;
    case shm::AgentStatus::NoDevice: out = L"ОЖИДАНИЕ IPHONE"; break;
    default: out = L"ПОДКЛЮЧЕНИЕ"; break;
    }
    if ((s.status == shm::AgentStatus::Streaming || s.status == shm::AgentStatus::Connected) && !s.device_name.empty())
        out += L"  ·  " + Widen(s.device_name);
    if (!s.transport.empty() && (s.status == shm::AgentStatus::Streaming || s.status == shm::AgentStatus::Connected))
        out += s.transport == "wifi" ? L"  ·  WI-FI" : L"  ·  USB";
    return out;
}

}  // namespace

PreviewWindow::PreviewWindow(HINSTANCE instance, Engine& engine) : instance_(instance), engine_(engine) {
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.put());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(dwrite_.put()));
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                               LR_DEFAULTCOLOR));
    wc.hbrBackground = CreateSolidBrush(RGB(7, 7, 7));
    wc.lpszClassName = L"TethercamMonoPreview";
    RegisterClassExW(&wc);
    quality_rows_.resize(5);
    for (int i = 0; i < 5; ++i) quality_rows_[i].quality = proto::Quality(i);
}

PreviewWindow::~PreviewWindow() {
    engine_.SetPreview(false);
    if (hwnd_) DestroyWindow(hwnd_);
}

void PreviewWindow::Show() {
    if (!hwnd_) {
        const UINT dpi = GetDpiForSystem();
        const int cw = 1200 * int(dpi) / 96, ch = 675 * int(dpi) / 96;  // 16:9 client
        RECT r{0, 0, cw, ch};
        AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int ww = r.right - r.left, wh = r.bottom - r.top;
        const int x = work.left + std::max(0L, (work.right - work.left - ww) / 2);
        const int y = work.top + std::max(0L, (work.bottom - work.top - wh) / 2);
        hwnd_ = CreateWindowExW(0, L"TethercamMonoPreview", L"Tethercam Mono", WS_OVERLAPPEDWINDOW, x, y, ww, wh,
                                nullptr, nullptr, instance_, this);
        // Pure black caption and a thin graphite border; no Mica tint.
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        const COLORREF caption = RGB(7, 7, 7), caption_text = RGB(232, 232, 232), border = RGB(32, 32, 32);
        DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
        DwmSetWindowAttribute(hwnd_, DWMWA_TEXT_COLOR, &caption_text, sizeof(caption_text));
        DwmSetWindowAttribute(hwnd_, DWMWA_BORDER_COLOR, &border, sizeof(border));
        const int corners = DWMWCP_DONOTROUND;  // square video window
        DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    }
    engine_.SetPreview(true);
    last_frame_ms_ = 0;
    last_anim_ms_ = 0;
    last_mouse_ms_ = GetTickCount64();
    chrome_ = 1;
    SetTimer(hwnd_, kTimerId, 15, nullptr);
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void PreviewWindow::Hide() {
    if (!hwnd_) return;
    quality_open_ = false;
    aperture_drag_ = false;
    KillTimer(hwnd_, kTimerId);
    ShowWindow(hwnd_, SW_HIDE);
    engine_.SetPreview(false);
}

wil::com_ptr<IDWriteTextFormat> PreviewWindow::MakeFormat(const wchar_t* family, float size,
                                                          DWRITE_FONT_WEIGHT weight) {
    wil::com_ptr<IDWriteTextFormat> fmt;
    if (FAILED(dwrite_->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, size, L"ru-ru", fmt.put())) ||
        !fmt) {
        fmt.reset();
        dwrite_->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, size, L"ru-ru", fmt.put());
    }
    if (fmt) {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return fmt;
}

bool PreviewWindow::CreateDeviceResources() {
    if (target_) return true;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const auto props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(d2d_->CreateHwndRenderTarget(
            props, D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(rc.right, rc.bottom)), target_.put())))
        return false;
    const UINT dpi = GetDpiForWindow(hwnd_);
    target_->SetDpi(float(dpi), float(dpi));
    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dpi_scale_ = dpi / 96.0f;

    target_->CreateSolidColorBrush(Gray(1), brush_.put());
    if (!round_stroke_) {
        const D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        d2d_->CreateStrokeStyle(sp, nullptr, 0, round_stroke_.put());
    }
    if (!brand_font_) {
        brand_font_ = MakeFormat(L"Segoe UI Variable Display", 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        micro_font_ = MakeFormat(L"Segoe UI Variable Text", 9.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        micro_bold_font_ = MakeFormat(L"Segoe UI Variable Text", 8.5f, DWRITE_FONT_WEIGHT_BOLD);
        status_font_ = MakeFormat(L"Segoe UI Variable Text", 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        title_font_ = MakeFormat(L"Segoe UI Variable Display", 31.0f, DWRITE_FONT_WEIGHT_SEMI_LIGHT);
        body_font_ = MakeFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_NORMAL);
        step_num_font_ = MakeFormat(L"Segoe UI Variable Text", 9.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        step_font_ = MakeFormat(L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_NORMAL);
        button_font_ = MakeFormat(L"Segoe UI Variable Text", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        button_caption_font_ = MakeFormat(L"Segoe UI Variable Text", 8.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        button_value_font_ = MakeFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        lens_font_ = MakeFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        menu_font_ = MakeFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM);
        menu_header_font_ = MakeFormat(L"Segoe UI Variable Text", 8.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        menu_note_font_ = MakeFormat(L"Segoe UI Variable Text", 9.0f, DWRITE_FONT_WEIGHT_NORMAL);
        pill_font_ = MakeFormat(L"Segoe UI Variable Text", 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        battery_font_ = MakeFormat(L"Segoe UI Variable Text", 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    }
    video_.reset();
    video_dirty_ = true;
    return true;
}

void PreviewWindow::Tick() {
    const uint64_t now = GetTickCount64();
    if (hwnd_ && engine_.CopyPreview(frame_, seq_)) {
        if (width_ != frame_.width || height_ != frame_.height) {
            width_ = frame_.width;
            height_ = frame_.height;
            video_.reset();
        }
        if (width_ && height_) {
            bgra_.resize(size_t(width_) * height_ * 4);
            image::Nv12ToBgra(frame_.View(), bgra_.data(), width_ * 4);
            last_frame_ms_ = now;
            video_dirty_ = true;
        }
    } else if (last_frame_ms_ && now - last_frame_ms_ > kStaleMs) {
        last_frame_ms_ = 0;
    }
    const Snapshot s = engine_.Get();
    std::wstring title = L"Tethercam Mono";
    if (!s.device_name.empty()) title += L" — " + Widen(s.device_name);
    if (title != title_) {
        SetWindowTextW(hwnd_, title.c_str());
        title_ = title;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void PreviewWindow::Layout(const Snapshot& s, float w, float h) {
    buttons_.clear();
    has_capsule_ = false;
    offline_ = {};

    // The video fills the whole window; controls float over it along the bottom edge.
    const float ctrl_top = h - 74, ctrl_bottom = h - 24, ctrl_cy = (ctrl_top + ctrl_bottom) / 2;

    // Offline content is centred as one block.
    {
        const bool has_button = NeedInstallButton(s.status);
        const bool has_steps = NeedSteps(s.status);
        float total = 60 + 22 + 12 + 10 + 42 + 6 + 50;
        if (has_button) total += 20 + 44;
        if (has_steps) total += 24 + 20;
        const float center_y = (70.0f + (h - 92.0f)) / 2;  // free space between header and dock
        float y = std::round(center_y - total / 2 + 2);
        offline_.icon_top = y;
        y += 60 + 22;
        offline_.eyebrow_top = y;
        y += 12 + 10;
        offline_.title_top = y;
        y += 42 + 6;
        offline_.body_top = y;
        y += 50;
        offline_.has_button = has_button;
        if (has_button) {
            y += 20;
            offline_.button_top = y;
            store_rect_ = D2D1::RectF(w / 2 - 126, y, w / 2 + 126, y + 44);
            buttons_.push_back({store_rect_, Action::InstallApple, -1, L"Открыть Microsoft Store", false, true,
                                Icon::None});
            y += 44;
        }
        offline_.has_steps = has_steps;
        if (has_steps) {
            y += 24;
            offline_.steps_top = y;
        }
    }

    const proto::Camera* current = nullptr;
    for (const auto& c : s.cameras)
        if (c.camera_id == s.selected_camera) current = &c;
    if (!current && !s.cameras.empty()) current = &s.cameras.front();
    if (current && current->position == proto::Position::Back) last_back_camera_ = current->camera_id;

    // Left: framing toggles.
    buttons_.push_back({D2D1::RectF(24, ctrl_top, 148, ctrl_bottom), Action::Mirror, -1, L"ЗЕРКАЛО", s.mirror, false,
                        Icon::Mirror});
    std::wstring rot = L"ПОВОРОТ";
    if (s.rotation) rot += L" " + std::to_wstring(s.rotation) + L"°";
    buttons_.push_back({D2D1::RectF(156, ctrl_top, 308, ctrl_bottom), Action::Rotate, -1, rot, s.rotation != 0,
                        false, Icon::Rotate});

    // Cinematic Video: a toggle above the left dock, and the aperture slider while it is on.
    has_aperture_ = false;
    if (s.cinematic_supported) {
        const float bar_top = ctrl_top - 8 - 44;
        const D2D1_RECT_F cine = D2D1::RectF(24, bar_top, 24 + 118, bar_top + 44);
        buttons_.push_back({cine, Action::Cinematic, -1, L"КИНО", s.cinematic_enabled, false, Icon::Aperture});
        if (s.cinematic_enabled && s.cinematic_max_aperture_x100 > s.cinematic_min_aperture_x100) {
            has_aperture_ = true;
            aperture_rect_ = D2D1::RectF(cine.right + 8, bar_top, cine.right + 8 + 292, bar_top + 44);
            aperture_track_l_ = aperture_rect_.left + 122;
            aperture_track_r_ = aperture_rect_.right - 20;
        }
    }
    if (!has_aperture_) aperture_drag_ = false;

    // Centre: back-lens selector.
    std::vector<const proto::Camera*> lenses;
    if (current && current->position == proto::Position::Back)
        for (const auto& c : s.cameras)
            if (c.position == proto::Position::Back) lenses.push_back(&c);
    std::stable_sort(lenses.begin(), lenses.end(), [](auto* a, auto* b) { return ZoomFactor(*a) < ZoomFactor(*b); });
    if (lenses.size() > 1) {
        has_capsule_ = true;
        const float pill_w = 70, gap = 4, pad = 4;
        const float cap_h = 46;
        const float total = float(lenses.size()) * pill_w + float(lenses.size() - 1) * gap + 2 * pad;
        const float x0 = w / 2 - total / 2;
        capsule_rect_ = D2D1::RectF(x0, ctrl_cy - cap_h / 2, x0 + total, ctrl_cy + cap_h / 2);
        float x = x0 + pad;
        for (auto* c : lenses) {
            buttons_.push_back({D2D1::RectF(x, ctrl_cy - 19, x + pill_w, ctrl_cy + 19), Action::Lens, c->camera_id,
                                LensText(*c), c == current, false, Icon::None});
            x += pill_w + gap;
        }
    }

    // Right: quality selector and front/back switch.
    bool has_front = false, has_back = false;
    for (const auto& c : s.cameras) (c.position == proto::Position::Front ? has_front : has_back) = true;
    float right_edge = w - 24;
    if (has_front && has_back) {
        D2D1_RECT_F flip = D2D1::RectF(right_edge - 116, ctrl_top, right_edge, ctrl_bottom);
        buttons_.push_back({flip, Action::Flip, -1, L"СМЕНИТЬ", false, false, Icon::Switch});
        right_edge = flip.left - 8;
    }
    quality_rect_ = D2D1::RectF(right_edge - 176, ctrl_top, right_edge, ctrl_bottom);
    buttons_.push_back({quality_rect_, Action::Quality, -1, L"", quality_open_, false, Icon::None});
}

void PreviewWindow::LayoutQualityPopup() {
    const float width = 248, pad = 8, header = 34, row_h = 36, footer = 28;
    const float height = pad + header + 5 * row_h + footer + pad;
    const float right = quality_rect_.right;
    const float bottom = quality_rect_.top - 10;
    const float left = std::max(16.0f, right - width);
    popup_rect_ = D2D1::RectF(left, bottom - height, left + width, bottom);
    float y = popup_rect_.top + pad + header;
    for (auto& row : quality_rows_) {
        row.rect = D2D1::RectF(popup_rect_.left + pad, y, popup_rect_.right - pad, y + row_h);
        y += row_h;
    }
}

const PreviewWindow::Button* PreviewWindow::HitTest(float x, float y) const {
    if (chrome_ < 0.5f) return nullptr;  // the faded overlay is not clickable
    for (const auto& b : buttons_)
        if (x >= b.rect.left && x <= b.rect.right && y >= b.rect.top && y <= b.rect.bottom) return &b;
    return nullptr;
}

const PreviewWindow::QualityRow* PreviewWindow::HitTestRow(float x, float y) const {
    if (!quality_open_) return nullptr;
    for (const auto& row : quality_rows_)
        if (x >= row.rect.left && x <= row.rect.right && y >= row.rect.top && y <= row.rect.bottom) return &row;
    return nullptr;
}

bool PreviewWindow::InteractiveAt(float x, float y) const {
    if (quality_open_ && x >= popup_rect_.left && x <= popup_rect_.right && y >= popup_rect_.top &&
        y <= popup_rect_.bottom) {
        const auto* row = HitTestRow(x, y);
        return row && row->enabled;
    }
    return ApertureHit(x, y) || HitTest(x, y) != nullptr;
}

bool PreviewWindow::ApertureHit(float x, float y) const {
    return has_aperture_ && x >= aperture_rect_.left && x <= aperture_rect_.right && y >= aperture_rect_.top &&
           y <= aperture_rect_.bottom;
}

uint16_t PreviewWindow::ApertureFromX(float x) const {
    const Snapshot s = engine_.Get();
    const uint16_t lo = s.cinematic_min_aperture_x100, hi = s.cinematic_max_aperture_x100;
    if (hi <= lo) return lo;
    const float t = std::clamp((x - aperture_track_l_) / (aperture_track_r_ - aperture_track_l_), 0.0f, 1.0f);
    const int v = int(std::lround((lo + t * float(hi - lo)) / 10.0f)) * 10;  // 0.1 f-stop steps
    return static_cast<uint16_t>(std::clamp(v, int(lo), int(hi)));
}

void PreviewWindow::ToggleQuality() {
    quality_open_ = !quality_open_;
    last_mouse_ms_ = GetTickCount64();
    last_anim_ms_ = GetTickCount64();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void PreviewWindow::Click(float x, float y) {
    last_mouse_ms_ = GetTickCount64();
    if (quality_open_) {
        if (x >= popup_rect_.left && x <= popup_rect_.right && y >= popup_rect_.top && y <= popup_rect_.bottom) {
            const QualityRow* row = HitTestRow(x, y);
            if (row && row->enabled) {
                engine_.SetQuality(row->quality);
                quality_open_ = false;
            }
            return;
        }
        quality_open_ = false;
    }
    const Button* b = HitTest(x, y);
    if (!b) return;
    const Snapshot s = engine_.Get();
    switch (b->action) {
    case Action::Quality:
        ToggleQuality();
        break;
    case Action::Lens:
        engine_.SelectCamera(b->camera_id);
        break;
    case Action::Mirror:
        engine_.SetMirror(!s.mirror);
        break;
    case Action::Rotate:
        engine_.SetRotation(uint16_t((s.rotation + 90) % 360));
        break;
    case Action::Cinematic:
        engine_.SetCinematic(!s.cinematic_enabled);
        break;
    case Action::Flip: {
        bool on_front = false;
        for (const auto& c : s.cameras)
            if (c.camera_id == s.selected_camera) on_front = c.position == proto::Position::Front;
        int target = -1;
        for (const auto& c : s.cameras) {
            if (on_front && c.position == proto::Position::Back &&
                (c.camera_id == last_back_camera_ || (target < 0 && c.lens == proto::Lens::Wide)))
                target = c.camera_id;
            if (!on_front && c.position == proto::Position::Front) target = c.camera_id;
        }
        if (target >= 0) engine_.SelectCamera(target);
        break;
    }
    case Action::InstallApple: {
        const HINSTANCE r = ShellExecuteW(hwnd_, L"open", L"ms-windows-store://pdp/?ProductId=9NP83LWLPZ9K", nullptr,
                                          nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(r) <= 32)
            ShellExecuteW(hwnd_, L"open", L"https://apps.microsoft.com/detail/9np83lwlpz9k", nullptr, nullptr,
                          SW_SHOWNORMAL);
        break;
    }
    }
}

namespace {
// Tracking is exposed by IDWriteTextLayout1 (Windows 8.1+); the base interface has no method for it.
void SetTracking(IDWriteTextLayout* layout, float spacing) {
    if (spacing == 0 || !layout) return;
    wil::com_ptr<IDWriteTextLayout1> l1;
    if (SUCCEEDED(layout->QueryInterface(__uuidof(IDWriteTextLayout1), reinterpret_cast<void**>(l1.put()))))
        l1->SetCharacterSpacing(spacing, spacing, 0, DWRITE_TEXT_RANGE{0, UINT32_MAX});
}
}  // namespace

float PreviewWindow::TextWidth(const std::wstring& text, IDWriteTextFormat* fmt, float spacing) {
    if (text.empty()) return 0;
    wil::com_ptr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(text.c_str(), UINT32(text.size()), fmt, 2000.0f, 100.0f, layout.put())))
        return 0;
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    SetTracking(layout.get(), spacing);
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

void PreviewWindow::Text(const std::wstring& text, IDWriteTextFormat* fmt, D2D1_RECT_F rect, D2D1_COLOR_F color,
                         DWRITE_TEXT_ALIGNMENT align, float spacing, bool wrap) {
    if (text.empty() || !fmt) return;
    const float w = std::max(1.0f, rect.right - rect.left), h = std::max(1.0f, rect.bottom - rect.top);
    wil::com_ptr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(text.c_str(), UINT32(text.size()), fmt, w, h, layout.put()))) return;
    layout->SetTextAlignment(align);
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    SetTracking(layout.get(), spacing);
    brush_->SetColor(color);
    target_->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.get(), brush_.get());
}

void PreviewWindow::Render() {
    if (!CreateDeviceResources()) return;
    const D2D1_SIZE_F size = target_->GetSize();
    const float w = size.width, h = size.height;
    const Snapshot s = engine_.Get();
    const uint64_t now = GetTickCount64();
    const bool live = last_frame_ms_ != 0 && width_ && height_ && now - last_frame_ms_ <= kStaleMs;

    const float dt = last_anim_ms_ ? float(std::min<uint64_t>(now - last_anim_ms_, 100)) : 16.0f;
    last_anim_ms_ = now;
    const float k = 1.0f - std::exp(-dt / 55.0f);

    // The overlay stays visible while offline, while the quality menu is open, and for a few seconds
    // after mouse or keyboard activity; otherwise it fades off the live picture.
    const bool hold_ui = !live || quality_open_ || now - last_mouse_ms_ < kIdleHideMs;
    chrome_ += ((hold_ui ? 1.0f : 0.0f) - chrome_) * (hold_ui ? std::min(1.0f, 2.2f * k) : 0.85f * k);
    chrome_ = std::clamp(chrome_, 0.0f, 1.0f);

    Layout(s, w, h);
    LayoutQualityPopup();

    const proto::Camera* current = nullptr;
    for (const auto& c : s.cameras)
        if (c.camera_id == s.selected_camera) current = &c;
    if (!current && !s.cameras.empty()) current = &s.cameras.front();
    for (auto& row : quality_rows_) row.enabled = !current || SupportsQuality(current->formats, row.quality);

    for (auto& b : buttons_) {
        Anim& a = anims_[Key(b)];
        const bool over = HitTest(mouse_x_, mouse_y_) == &b;
        a.hover += ((over ? 1.0f : 0.0f) - a.hover) * k;
        a.press += ((pressed_key_ == Key(b) && over ? 1.0f : 0.0f) - a.press) * std::min(1.0f, 2.2f * k);
        a.active += ((b.active ? 1.0f : 0.0f) - a.active) * k;
    }
    for (auto& row : quality_rows_) {
        const bool over = quality_open_ && mouse_x_ >= row.rect.left && mouse_x_ <= row.rect.right &&
                          mouse_y_ >= row.rect.top && mouse_y_ <= row.rect.bottom;
        row.anim.hover += ((over && row.enabled ? 1.0f : 0.0f) - row.anim.hover) * k;
        // The selected preference stays marked even when this lens cannot deliver it.
        row.anim.active += ((quality_open_ && s.quality == row.quality ? 1.0f : 0.0f) - row.anim.active) * k;
    }
    popup_alpha_ += ((quality_open_ ? 1.0f : 0.0f) - popup_alpha_) * (quality_open_ ? std::min(1.0f, 2.0f * k) : k);

    target_->BeginDraw();
    target_->Clear(Gray(0.02f));

    RenderVideo(live, w, h);

    if (live) {
        if (chrome_ > 0.002f) {
            // One opacity layer fades the scrims, branding, pills and controls together.
            D2D1_LAYER_PARAMETERS lp{};
            lp.contentBounds = D2D1::InfiniteRect();
            lp.opacity = chrome_;
            lp.maskTransform = D2D1::Matrix3x2F::Identity();
            lp.layerOptions = D2D1_LAYER_OPTIONS_NONE;
            target_->PushLayer(lp, nullptr);
            RenderScrims(w, h);
            RenderHeader(s, live, w);
            DrawLivePill(s, live);
            DrawBatteryPill(s, w);
            RenderDock(k);
            target_->PopLayer();
        }
    } else {
        RenderOffline(s, w, h);
        RenderHeader(s, live, w);
        RenderDock(k);
    }
    RenderQualityPopup();

    if (target_->EndDraw() == D2DERR_RECREATE_TARGET) {
        target_.reset();
        video_.reset();
    }
}

void PreviewWindow::RenderVideo(bool live, float w, float h) {
    if (!live || !width_ || !height_) return;
    if (video_dirty_) {
        const auto bsize = video_ ? video_->GetPixelSize() : D2D1_SIZE_U{};
        if (!video_ || bsize.width != width_ || bsize.height != height_) {
            video_.reset();
            target_->CreateBitmap(D2D1::SizeU(width_, height_), bgra_.data(), width_ * 4,
                                  D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                                           D2D1_ALPHA_MODE_IGNORE)),
                                  video_.put());
        } else {
            video_->CopyFromMemory(nullptr, bgra_.data(), width_ * 4);
        }
        video_dirty_ = false;
    }
    if (!video_) return;
    // Full-bleed, square edges: the picture fills the window, letterboxed against black.
    float vw = w, vh = w * height_ / width_;
    if (vh > h) {
        vh = h;
        vw = h * width_ / height_;
    }
    target_->DrawBitmap(video_.get(),
                        D2D1::RectF((w - vw) / 2, (h - vh) / 2, (w + vw) / 2, (h + vh) / 2), 1.0f,
                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void PreviewWindow::RenderScrims(float w, float h) {
    auto scrim = [&](std::initializer_list<D2D1_GRADIENT_STOP> stops, float y0, float y1) {
        wil::com_ptr<ID2D1GradientStopCollection> collection;
        if (FAILED(target_->CreateGradientStopCollection(stops.begin(), UINT32(stops.size()), collection.put())))
            return;
        wil::com_ptr<ID2D1LinearGradientBrush> gradient;
        if (FAILED(target_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, y0), D2D1::Point2F(0, y1)), collection.get(),
                gradient.put())))
            return;
        target_->FillRectangle(D2D1::RectF(0, y0, w, y1), gradient.get());
    };
    scrim({{0.0f, Gray(0, 0.70f)}, {0.55f, Gray(0, 0.34f)}, {1.0f, Gray(0, 0.0f)}}, 0, 122);
    scrim({{0.0f, Gray(0, 0.0f)}, {0.45f, Gray(0, 0.36f)}, {1.0f, Gray(0, 0.90f)}}, h - 170, h);
}

void PreviewWindow::RenderHeader(const Snapshot& s, bool live, float w) {
    const std::wstring t1 = L"TETHER", t2 = L"CAM";
    const float spacing = 1.1f;
    float x = 28;
    const float w1 = TextWidth(t1, brand_font_.get(), spacing);
    const float w2 = TextWidth(t2, brand_font_.get(), spacing);
    Text(t1, brand_font_.get(), D2D1::RectF(x, 0, x + w1 + 30, 72), Gray(0.96f), DWRITE_TEXT_ALIGNMENT_LEADING,
         spacing);
    x += w1 + 2;
    Text(t2, brand_font_.get(), D2D1::RectF(x, 0, x + w2 + 30, 72), Gray(0.47f), DWRITE_TEXT_ALIGNMENT_LEADING,
         spacing);
    x += w2 + 12;
    const D2D1_RECT_F badge = D2D1::RectF(x, 27, x + 48, 45);
    brush_->SetColor(Gray(1, 0.28f));
    target_->DrawRectangle(badge, brush_.get(), 1.0f);
    Text(L"MONO", micro_bold_font_.get(), badge, Gray(0.72f), DWRITE_TEXT_ALIGNMENT_CENTER, 1.0f);

    const std::wstring status = HeaderStatus(s, live);
    const float sw = TextWidth(status, status_font_.get(), 0.8f);
    const float right = w - 28;
    const float tx = right - sw;
    float text_v = 0.86f, dot_v = 0.55f;
    if (live && s.status == shm::AgentStatus::Streaming) {
        text_v = 0.96f;
        dot_v = 0.98f;
    } else if (s.status == shm::AgentStatus::Connected) {
        text_v = 0.86f;
        dot_v = 0.75f;
    } else if (s.status == shm::AgentStatus::AppNotOpen || s.status == shm::AgentStatus::PausedOnPhone) {
        text_v = 0.72f;
        dot_v = 0.55f;
    } else {
        text_v = 0.62f;
        dot_v = 0.38f;
    }
    Text(status, status_font_.get(), D2D1::RectF(tx, 0, right + 20, 72), Gray(text_v),
         DWRITE_TEXT_ALIGNMENT_LEADING, 0.8f);
    brush_->SetColor(Gray(dot_v));
    target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tx - 11, 36), 3.0f, 3.0f), brush_.get());
}

void PreviewWindow::DrawLivePill(const Snapshot& s, bool live) {
    const uint32_t vw = s.width ? s.width : width_, vh = s.height ? s.height : height_;
    const uint32_t fps = s.fps;
    std::wstring detail = std::format(L"{} × {}", vw, vh);
    if (fps) detail += std::format(L"   ·   {} FPS", fps);
    if (s.cinematic_enabled && s.cinematic_supported) {
        const uint16_t ap = s.cinematic_aperture_x100 ? s.cinematic_aperture_x100 : s.cinematic_default_aperture_x100;
        detail += ap ? std::format(L"   ·   КИНО f/{:.1f}", ap / 100.0) : L"   ·   КИНО";
    }
    if (s.bitrate_kbps) detail += std::format(L"   ·   {:.1f} Мбит/с", s.bitrate_kbps / 1000.0);
    if (!live) detail = L"";

    const float live_w = TextWidth(L"LIVE", pill_font_.get(), 0.9f);
    const float detail_w = TextWidth(detail, pill_font_.get(), 0.15f);
    const float pill_w = 28 + live_w + (detail.empty() ? 0 : 20 + detail_w + 12) + 16;
    const D2D1_RECT_F pill = D2D1::RectF(28, 64, 28 + pill_w, 94);
    brush_->SetColor(Gray(0.0f, 0.66f));
    target_->FillRectangle(pill, brush_.get());
    brush_->SetColor(Gray(1, 0.14f));
    target_->DrawRectangle(pill, brush_.get(), 1.0f);

    const float cy = (pill.top + pill.bottom) / 2;
    brush_->SetColor(Gray(0.98f));
    target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pill.left + 17, cy), 3.0f, 3.0f), brush_.get());
    Text(L"LIVE", pill_font_.get(), D2D1::RectF(pill.left + 27, pill.top, pill.left + 80, pill.bottom),
         Gray(0.97f), DWRITE_TEXT_ALIGNMENT_LEADING, 0.9f);
    if (!detail.empty()) {
        const float dx = pill.left + 27 + live_w + 11;
        brush_->SetColor(Gray(1, 0.22f));
        target_->DrawLine(D2D1::Point2F(dx, pill.top + 9), D2D1::Point2F(dx, pill.bottom - 9), brush_.get(), 1.0f);
        Text(detail, pill_font_.get(), D2D1::RectF(dx + 11, pill.top, pill.right - 6, pill.bottom), Gray(0.86f),
             DWRITE_TEXT_ALIGNMENT_LEADING, 0.15f);
    }
}

void PreviewWindow::DrawBatteryPill(const Snapshot& s, float w) {
    if (s.battery < 0) return;
    const float wdt = 70;
    const D2D1_RECT_F pill = D2D1::RectF(w - 28 - wdt, 64, w - 28, 94);
    brush_->SetColor(Gray(0.0f, 0.66f));
    target_->FillRectangle(pill, brush_.get());
    brush_->SetColor(Gray(1, 0.14f));
    target_->DrawRectangle(pill, brush_.get(), 1.0f);

    const float cy = (pill.top + pill.bottom) / 2;
    const D2D1_RECT_F body = D2D1::RectF(pill.left + 14, cy - 5.5f, pill.left + 36, cy + 5.5f);
    brush_->SetColor(Gray(1, 0.72f));
    target_->DrawRectangle(body, brush_.get(), 1.2f);
    target_->FillRectangle(D2D1::RectF(body.right + 0.5f, cy - 2.2f, body.right + 2.6f, cy + 2.2f), brush_.get());
    const float frac = std::clamp(s.battery / 100.0f, 0.0f, 1.0f);
    if (frac > 0.01f) {
        brush_->SetColor(Gray(0.95f));
        target_->FillRectangle(D2D1::RectF(body.left + 2.2f, body.top + 2.2f, body.left + 2.2f + 17.6f * frac,
                                           body.bottom - 2.2f),
                               brush_.get());
    }
    Text(std::format(L"{}%", s.battery), battery_font_.get(), D2D1::RectF(pill.left + 43, pill.top, pill.right, pill.bottom),
         Gray(0.84f), DWRITE_TEXT_ALIGNMENT_LEADING, 0.15f);
}

void PreviewWindow::DrawCameraSketch(float cx, float top, D2D1_COLOR_F color) {
    const auto shape = [&](const D2D1_RECT_F& r) {
        brush_->SetColor(Gray(0.02f));
        target_->FillRectangle(r, brush_.get());
        brush_->SetColor(color);
        target_->DrawRectangle(r, brush_.get(), 1.8f);
    };
    // Hump first, then the body covers its lower edge.
    shape(D2D1::RectF(cx - 17, top + 5, cx + 7, top + 28));
    shape(D2D1::RectF(cx - 38, top + 13, cx + 38, top + 56));
    brush_->SetColor(color);
    target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, top + 35), 12.0f, 12.0f), brush_.get(), 1.8f,
                         round_stroke_.get());
    target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, top + 35), 2.8f, 2.8f), brush_.get());
    brush_->SetColor(Gray(1, 0.42f));
    target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 26, top + 24), 2.1f, 2.1f), brush_.get());
}

void PreviewWindow::RenderOffline(const Snapshot& s, float w, float h) {
    (void)h;
    const float cx = w / 2;
    const OfflineCopy copy = CopyFor(s.status);

    DrawCameraSketch(cx, offline_.icon_top, Gray(1, 0.55f));

    Text(L"КАМЕРА IPHONE", micro_font_.get(),
         D2D1::RectF(cx - 220, offline_.eyebrow_top, cx + 220, offline_.eyebrow_top + 12), Gray(0.46f),
         DWRITE_TEXT_ALIGNMENT_CENTER, 1.15f);
    Text(copy.title, title_font_.get(),
         D2D1::RectF(cx - 430, offline_.title_top, cx + 430, offline_.title_top + 42), Gray(0.94f),
         DWRITE_TEXT_ALIGNMENT_CENTER, 0.0f);
    Text(copy.body, body_font_.get(),
         D2D1::RectF(cx - 300, offline_.body_top, cx + 300, offline_.body_top + 50), Gray(0.54f),
         DWRITE_TEXT_ALIGNMENT_CENTER, 0.0f, true);

    if (offline_.has_steps) {
        const auto steps = StepsFor(s.status);
        const float gap = 30, num_gap = 8;
        std::vector<float> widths;
        float total = 0;
        for (const auto& [num, label] : steps) {
            const float iw = TextWidth(num, step_num_font_.get(), 0.8f) + num_gap +
                             TextWidth(label, step_font_.get(), 0.1f);
            widths.push_back(iw);
            total += iw;
        }
        total += gap * float(steps.size() - 1);
        float x = cx - total / 2;
        for (size_t i = 0; i < steps.size(); ++i) {
            const float nw = TextWidth(steps[i].first, step_num_font_.get(), 0.8f);
            const float lw = widths[i] - nw - num_gap;
            Text(steps[i].first, step_num_font_.get(),
                 D2D1::RectF(x, offline_.steps_top, x + nw + 8, offline_.steps_top + 20), Gray(0.42f),
                 DWRITE_TEXT_ALIGNMENT_LEADING, 0.8f);
            Text(steps[i].second, step_font_.get(),
                 D2D1::RectF(x + nw + num_gap, offline_.steps_top, x + nw + num_gap + lw + 8,
                             offline_.steps_top + 20),
                 Gray(0.65f), DWRITE_TEXT_ALIGNMENT_LEADING, 0.1f);
            x += widths[i];
            if (i + 1 < steps.size()) {
                brush_->SetColor(Gray(1, 0.20f));
                target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + gap / 2, offline_.steps_top + 10), 1.6f, 1.6f),
                                     brush_.get());
                x += gap;
            }
        }
    }
}

void PreviewWindow::DrawIcon(Icon icon, float cx, float cy, D2D1_COLOR_F color) {
    brush_->SetColor(color);
    const float sw = 1.45f;
    auto line = [&](float x1, float y1, float x2, float y2) {
        target_->DrawLine(D2D1::Point2F(cx + x1, cy + y1), D2D1::Point2F(cx + x2, cy + y2), brush_.get(), sw,
                          round_stroke_.get());
    };
    switch (icon) {
    case Icon::Mirror:
        line(0, -7, 0, -2.2f);
        line(0, 2.2f, 0, 7);
        line(-7, -5, -2.4f, 0);
        line(-2.4f, 0, -7, 5);
        line(-7, 5, -7, -5);
        line(7, -5, 2.4f, 0);
        line(2.4f, 0, 7, 5);
        line(7, 5, 7, -5);
        break;
    case Icon::Rotate: {
        const float rad = 3.14159265f / 180.0f;
        const float r = 6.7f, a0 = -40.0f * rad, a1 = 250.0f * rad;
        D2D1_POINT_2F prev{};
        for (int i = 0; i <= 22; ++i) {
            const float t = a0 + (a1 - a0) * float(i) / 22.0f;
            const D2D1_POINT_2F p{cx + r * std::cos(t), cy + r * std::sin(t)};
            if (i) target_->DrawLine(prev, p, brush_.get(), sw, round_stroke_.get());
            prev = p;
        }
        const float tx = -std::sin(a1), ty = std::cos(a1);
        const float bx = prev.x - tx * 4.6f, by = prev.y - ty * 4.6f;
        target_->DrawLine(prev, D2D1::Point2F(bx - ty * 3.0f, by + tx * 3.0f), brush_.get(), sw, round_stroke_.get());
        target_->DrawLine(prev, D2D1::Point2F(bx + ty * 3.0f, by - tx * 3.0f), brush_.get(), sw, round_stroke_.get());
        break;
    }
    case Icon::Switch:
        line(-7, -3, 7, -3);
        line(7, -3, 3.6f, -6.2f);
        line(7, -3, 3.6f, 0.2f);
        line(7, 3, -7, 3);
        line(-7, 3, -3.6f, -0.2f);
        line(-7, 3, -3.6f, 6.2f);
        break;
    case Icon::ChevronDown:
        line(-4.5f, -2.0f, 0, 2.5f);
        line(0, 2.5f, 4.5f, -2.0f);
        break;
    case Icon::ChevronUp:
        line(-4.5f, 2.0f, 0, -2.5f);
        line(0, -2.5f, 4.5f, 2.0f);
        break;
    case Icon::Aperture:
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.6f, 6.6f), brush_.get(), sw, round_stroke_.get());
        line(-4.4f, -2.6f, 4.4f, -2.6f);
        line(-4.4f, -2.6f, -1.8f, 2.4f);
        line(4.4f, -2.6f, 1.8f, 2.4f);
        line(-1.8f, 2.4f, 1.8f, 2.4f);
        break;
    case Icon::None:
        break;
    }
}

void PreviewWindow::DrawButton(const Button& b) {
    const Anim& a = anims_[Key(b)];
    const float pop = 1.0f - 0.035f * a.press;
    const float cx = (b.rect.left + b.rect.right) / 2, cy = (b.rect.top + b.rect.bottom) / 2;
    const float hw = (b.rect.right - b.rect.left) / 2 * pop, hh = (b.rect.bottom - b.rect.top) / 2 * pop;
    const D2D1_RECT_F r = D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);

    if (b.action == Action::Lens) {
        const float bg_a = std::clamp(std::max(a.hover * 0.85f, a.active), 0.0f, 1.0f);
        if (bg_a > 0.01f) {
            brush_->SetColor(Mix(Gray(0.11f), Gray(0.96f), a.active));
            target_->FillRectangle(r, brush_.get());
        }
        const D2D1_COLOR_F color = Mix(Mix(Gray(0.64f), Gray(1.0f), a.hover), Gray(0.03f), a.active);
        Text(b.text, lens_font_.get(), r, color, DWRITE_TEXT_ALIGNMENT_CENTER, 0.15f);
        return;
    }

    if (b.primary) {
        brush_->SetColor(Mix(Gray(0.94f), Gray(1.0f), a.hover));
        target_->FillRectangle(r, brush_.get());
        Text(b.text, button_value_font_.get(), r, Gray(0.03f), DWRITE_TEXT_ALIGNMENT_CENTER, 0.3f);
        return;
    }

    if (b.action == Action::Quality) {
        D2D1_COLOR_F bg = Mix(Gray(0.075f), Gray(0.125f), a.hover);
        bg = Mix(bg, Gray(0.17f), a.active);
        brush_->SetColor(bg);
        target_->FillRectangle(r, brush_.get());
        D2D1_COLOR_F border = Mix(Gray(0.16f), Gray(0.33f), a.hover);
        border = Mix(border, Gray(0.36f), a.active);
        brush_->SetColor(border);
        target_->DrawRectangle(r, brush_.get(), 1.0f);
        Text(L"КАЧЕСТВО", button_caption_font_.get(),
             D2D1::RectF(r.left + 15, r.top + 7, r.right - 30, r.top + 20), Gray(0.48f),
             DWRITE_TEXT_ALIGNMENT_LEADING, 0.9f);
        Text(QualityButtonLabel(engine_.Get().quality), button_value_font_.get(),
             D2D1::RectF(r.left + 15, r.top + 21, r.right - 28, r.bottom - 5), Gray(0.95f),
             DWRITE_TEXT_ALIGNMENT_LEADING, 0.1f);
        DrawIcon(quality_open_ ? Icon::ChevronUp : Icon::ChevronDown, r.right - 22, cy + 3, Gray(0.68f));
        return;
    }

    // Dark toggle / action button.
    D2D1_COLOR_F bg = Mix(Gray(0.075f), Gray(0.125f), a.hover);
    bg = Mix(bg, Gray(0.95f), a.active);
    brush_->SetColor(bg);
    target_->FillRectangle(r, brush_.get());
    D2D1_COLOR_F border = Mix(Gray(0.16f), Gray(0.33f), a.hover);
    border = Mix(border, Gray(0.95f), a.active);
    brush_->SetColor(border);
    target_->DrawRectangle(r, brush_.get(), 1.0f);
    const D2D1_COLOR_F content = Mix(Mix(Gray(0.76f), Gray(1.0f), a.hover), Gray(0.03f), a.active);
    const float icon_x = r.left + 25;
    DrawIcon(b.icon, icon_x, cy, content);
    Text(b.text, button_font_.get(), D2D1::RectF(r.left + 40, r.top, r.right - 6, r.bottom), content,
         DWRITE_TEXT_ALIGNMENT_LEADING, 0.35f);
}

void PreviewWindow::RenderDock(float k) {
    (void)k;
    if (has_capsule_) {
        brush_->SetColor(Gray(0.055f));
        target_->FillRectangle(capsule_rect_, brush_.get());
        brush_->SetColor(Gray(1, 0.09f));
        target_->DrawRectangle(capsule_rect_, brush_.get(), 1.0f);
    }
    for (const auto& b : buttons_) DrawButton(b);
    if (has_aperture_) DrawAperturePanel();
}

void PreviewWindow::DrawAperturePanel() {
    const Snapshot s = engine_.Get();
    const D2D1_RECT_F r = aperture_rect_;
    const float cy = (r.top + r.bottom) / 2;
    uint16_t ap = aperture_drag_ ? aperture_drag_value_ : s.cinematic_aperture_x100;
    if (!ap) ap = s.cinematic_default_aperture_x100;
    if (!ap) ap = s.cinematic_min_aperture_x100;

    brush_->SetColor(Gray(0.075f));
    target_->FillRectangle(r, brush_.get());
    brush_->SetColor(Gray(0.16f));
    target_->DrawRectangle(r, brush_.get(), 1.0f);
    Text(L"ДИАФРАГМА", button_caption_font_.get(), D2D1::RectF(r.left + 15, r.top + 7, r.left + 112, r.top + 20),
         Gray(0.48f), DWRITE_TEXT_ALIGNMENT_LEADING, 0.9f);
    Text(std::format(L"f/{:.1f}", ap / 100.0), button_value_font_.get(),
         D2D1::RectF(r.left + 15, r.top + 21, r.left + 112, r.bottom - 5), Gray(0.95f), DWRITE_TEXT_ALIGNMENT_LEADING,
         0.1f);

    // Slider: f-number grows to the right (less blur).
    const float ty = r.top + 31;
    const float lo = s.cinematic_min_aperture_x100, hi = s.cinematic_max_aperture_x100;
    const float t = hi > lo ? std::clamp((float(ap) - lo) / (hi - lo), 0.0f, 1.0f) : 0.0f;
    const float hx = aperture_track_l_ + t * (aperture_track_r_ - aperture_track_l_);
    brush_->SetColor(Gray(1, 0.22f));
    target_->FillRectangle(D2D1::RectF(aperture_track_l_, ty - 1, aperture_track_r_, ty + 1), brush_.get());
    brush_->SetColor(Gray(0.86f));
    target_->FillRectangle(D2D1::RectF(aperture_track_l_, ty - 1, std::max(aperture_track_l_ + 1, hx), ty + 1), brush_.get());
    brush_->SetColor(Gray(0.97f));
    target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hx, ty), 5.0f, 5.0f), brush_.get());
    (void)cy;
}

void PreviewWindow::RenderQualityPopup() {
    if (popup_alpha_ <= 0.01f) return;
    const float a = std::clamp(popup_alpha_, 0.0f, 1.0f);
    const float off = (1.0f - popup_alpha_) * 8.0f;
    const D2D1_RECT_F p = D2D1::RectF(popup_rect_.left, popup_rect_.top + off, popup_rect_.right,
                                      popup_rect_.bottom + off);

    for (int i = 3; i >= 1; --i) {
        const float e = 2.5f * i;
        brush_->SetColor(Gray(0.0f, 0.075f * a));
        target_->FillRectangle(D2D1::RectF(p.left - e, p.top - e + 3, p.right + e, p.bottom + e + 3), brush_.get());
    }
    brush_->SetColor(Gray(0.067f, a));
    target_->FillRectangle(p, brush_.get());
    brush_->SetColor(Gray(1, 0.16f * a));
    target_->DrawRectangle(p, brush_.get(), 1.0f);

    Text(L"КАЧЕСТВО ЗАХВАТА", menu_header_font_.get(),
         D2D1::RectF(p.left + 16, p.top + 9, p.right - 16, p.top + 33), Gray(0.50f, a), DWRITE_TEXT_ALIGNMENT_LEADING,
         1.0f);

    for (size_t i = 0; i < quality_rows_.size(); ++i) {
        const QualityRow& row = quality_rows_[i];
        const D2D1_RECT_F r = D2D1::RectF(row.rect.left, row.rect.top + off, row.rect.right, row.rect.bottom + off);
        const float act = row.anim.active;
        const float hov = row.enabled ? row.anim.hover : 0.0f;
        if (act > 0.01f) {
            brush_->SetColor(Gray(0.95f, act * a));
            target_->FillRectangle(r, brush_.get());
        }
        if (hov > 0.01f) {
            brush_->SetColor(Gray(0.115f, hov * (1.0f - act) * a));
            target_->FillRectangle(r, brush_.get());
        }

        D2D1_COLOR_F fg;
        if (!row.enabled)
            fg = Gray(0.32f + (0.46f - 0.32f) * act, 0.95f * a);
        else
            fg = Mix(Mix(Gray(0.76f), Gray(1.0f), hov), Gray(0.03f), act);
        if (row.enabled) fg.a = a;
        Text(QualityShort(row.quality), menu_font_.get(), D2D1::RectF(r.left + 14, r.top, r.right - 40, r.bottom), fg,
             DWRITE_TEXT_ALIGNMENT_LEADING, 0.15f);

        if (!row.enabled) {
            Text(L"НЕДОСТУПНО", menu_note_font_.get(), D2D1::RectF(r.left + 100, r.top, r.right - 12, r.bottom),
                 Gray(0.34f + (0.42f - 0.34f) * act, 0.85f * a), DWRITE_TEXT_ALIGNMENT_TRAILING, 0.8f);
        } else if (act > 0.01f) {
            brush_->SetColor(Gray(0.55f + (0.06f - 0.55f) * act, a));
            target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.right - 17, (r.top + r.bottom) / 2), 3.0f, 3.0f),
                                 brush_.get());
        }
        (void)i;
    }

    Text(L"4K60 может нагревать iPhone", menu_note_font_.get(),
         D2D1::RectF(p.left + 8, p.bottom - 27, p.right - 8, p.bottom - 7), Gray(0.42f, a),
         DWRITE_TEXT_ALIGNMENT_CENTER, 0.1f);
}

LRESULT CALLBACK PreviewWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<PreviewWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<PreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        auto dip = [self](LPARAM l, float& x, float& y) {
            x = GET_X_LPARAM(l) / self->dpi_scale_;
            y = GET_Y_LPARAM(l) / self->dpi_scale_;
        };
        switch (msg) {
        case kShowMessage:
            self->Show();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE && self->quality_open_) {
                self->quality_open_ = false;
                self->last_mouse_ms_ = GetTickCount64();
                self->last_anim_ms_ = GetTickCount64();
                return 0;
            }
            if (wp == 'Q' || wp == VK_F10) {
                self->ToggleQuality();
                return 0;
            }
            if (wp == 'M') {
                self->last_mouse_ms_ = GetTickCount64();
                self->engine_.SetMirror(!self->engine_.Get().mirror);
                return 0;
            }
            if (wp == 'R') {
                self->last_mouse_ms_ = GetTickCount64();
                const auto s = self->engine_.Get();
                self->engine_.SetRotation(uint16_t((s.rotation + 90) % 360));
                return 0;
            }
            break;
        case WM_TIMER:
            self->Tick();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            self->Render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            if (self->target_) self->target_->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
            self->video_dirty_ = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED: {
            self->target_.reset();
            self->dpi_scale_ = HIWORD(wp) / 96.0f;
            const RECT* r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE: {
            dip(lp, self->mouse_x_, self->mouse_y_);
            self->last_mouse_ms_ = GetTickCount64();
            if (self->aperture_drag_) {
                self->aperture_drag_value_ = self->ApertureFromX(self->mouse_x_);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            SetCursor(LoadCursorW(nullptr,
                                  self->aperture_drag_ || self->InteractiveAt(self->mouse_x_, self->mouse_y_) ? IDC_HAND
                                                                                                           : IDC_ARROW));
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            self->mouse_x_ = self->mouse_y_ = -1;
            self->pressed_key_ = -1;
            return 0;
        case WM_LBUTTONDOWN: {
            float x, y;
            dip(lp, x, y);
            self->mouse_x_ = x;
            self->mouse_y_ = y;
            self->last_mouse_ms_ = GetTickCount64();
            if (self->ApertureHit(x, y)) {
                self->quality_open_ = false;
                self->aperture_drag_ = true;
                self->aperture_drag_value_ = self->ApertureFromX(x);
                self->pressed_key_ = -1;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            const Button* b = self->HitTest(x, y);
            self->pressed_key_ = b ? Key(*b) : -1;
            if (b) SetCapture(hwnd);
            return 0;
        }
        case WM_LBUTTONUP: {
            float x, y;
            dip(lp, x, y);
            if (self->aperture_drag_) {
                self->aperture_drag_ = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                self->engine_.SetCinematicAperture(self->ApertureFromX(x));
                self->last_mouse_ms_ = GetTickCount64();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (GetCapture() == hwnd) ReleaseCapture();
            self->Click(x, y);
            self->pressed_key_ = -1;
            return 0;
        }
        case WM_CAPTURECHANGED:
            self->aperture_drag_ = false;
            self->pressed_key_ = -1;
            return 0;
        case WM_GETMINMAXINFO: {
            const UINT dpi = GetDpiForWindow(hwnd);
            RECT r{0, 0, 900 * int(dpi) / 96, 540 * int(dpi) / 96};
            AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = r.right - r.left;
            mmi->ptMinTrackSize.y = r.bottom - r.top;
            return 0;
        }
        case WM_CLOSE:
            self->Hide();  // keep the process in the tray
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace tethercam::agent
