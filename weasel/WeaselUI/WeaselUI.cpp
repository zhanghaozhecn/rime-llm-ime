#include "stdafx.h"
#include <WeaselUI.h>
#include "WeaselPanel.h"
#include <ShellScalingApi.h>
#include <cmath>
#include <cwctype>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace weasel;

// 自动精算提示条（2026-12-15；2026-12-16 样式统一）：独立顶层小窗，不占
// 常规候选框。绘制复用候选窗 UIStyle（weasel.yaml style/ 与配色方案：
// 背景/边框圆角/阴影/字体字号/文字色/内边距），与候选框同一套样式配置；
// 不抢焦点、不可点击（分层窗 + WS_EX_TRANSPARENT）。
static inline bool CloudHintColorTransparent(int c) {
  return (c & 0xff000000) == 0;
}
static inline Gdiplus::Color CloudHintColor(int c) {
  return Gdiplus::Color::MakeARGB((BYTE)((c >> 24) & 0xff), (BYTE)GetRValue(c),
                                  (BYTE)GetGValue(c), (BYTE)GetBValue(c));
}
static std::wstring CloudHintTrim(const std::wstring& s) {
  size_t a = 0, b = s.size();
  while (a < b && iswspace(s[a])) ++a;
  while (b > a && iswspace(s[b - 1])) --b;
  return s.substr(a, b - a);
}
static std::wstring CloudHintLower(std::wstring s) {
  for (auto& ch : s) ch = (wchar_t)towlower(ch);
  return s;
}
// 按 style/font_face（可逗号分隔候选、带 :weight/:italic 后缀）建 GDI+ 字体；
// 字号与候选框同口径：font_point * dpi / 72 像素。
static Gdiplus::Font* CloudHintBuildFont(const std::wstring& spec,
                                         int font_point,
                                         int dpi) {
  int px = (int)std::ceil((double)(font_point > 0 ? font_point : 12) * dpi /
                          72.0);
  if (px < 8) px = 8;
  size_t pos = 0;
  while (pos <= spec.size()) {
    size_t comma = spec.find(L',', pos);
    std::wstring item = spec.substr(
        pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos);
    pos = (comma == std::wstring::npos) ? spec.size() + 1 : comma + 1;
    size_t colon = item.find(L':');
    std::wstring name = CloudHintTrim(item.substr(0, colon));
    bool bold = false, italic = false;
    if (colon != std::wstring::npos) {
      std::wstring suffix = CloudHintLower(item.substr(colon + 1));
      size_t p2 = 0;
      while (p2 <= suffix.size()) {
        size_t c2 = suffix.find(L':', p2);
        std::wstring tok = CloudHintLower(CloudHintTrim(suffix.substr(
            p2, c2 == std::wstring::npos ? std::wstring::npos : c2 - p2)));
        p2 = (c2 == std::wstring::npos) ? suffix.size() + 1 : c2 + 1;
        if (tok == L"bold" || tok == L"heavy" || tok == L"black" ||
            tok == L"demi_bold" || tok == L"semi_bold" ||
            tok == L"extra_bold" || tok == L"ultra_bold" ||
            tok == L"medium")
          bold = true;
        if (tok == L"italic" || tok == L"oblique") italic = true;
      }
    }
    if (name.empty()) continue;
    Gdiplus::FontFamily ff(name.c_str());
    if (ff.GetLastStatus() != Gdiplus::Ok) continue;
    INT style = (bold ? Gdiplus::FontStyleBold : 0) |
                (italic ? Gdiplus::FontStyleItalic : 0);
    Gdiplus::Font* f = new Gdiplus::Font(
        &ff, (Gdiplus::REAL)px, style, Gdiplus::UnitPixel);
    if (f && f->GetLastStatus() == Gdiplus::Ok) return f;
    delete f;
  }
  const Gdiplus::FontFamily* generic = Gdiplus::FontFamily::GenericSansSerif();
  Gdiplus::Font* f = new Gdiplus::Font(
      generic, (Gdiplus::REAL)px, Gdiplus::FontStyleRegular,
      Gdiplus::UnitPixel);
  return f;
}

class CloudHintWindow {
 public:
  CloudHintWindow() = default;
  ~CloudHintWindow() { Destroy(); }

  bool Create(HWND parent) {
    if (hwnd_) return true;
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CloudHintWindow::WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WeaselCloudHintBar";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    RegisterClassExW(&wc);  // 已注册失败无害
    hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE |
            WS_EX_TRANSPARENT | WS_EX_LAYERED,
        L"WeaselCloudHintBar", L"", WS_POPUP, 0, 0, 0, 0, parent, nullptr,
        GetModuleHandleW(nullptr), this);
    return hwnd_ != nullptr;
  }

  void Destroy() {
    if (hwnd_) {
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
    if (font_) {
      delete font_;
      font_ = nullptr;
    }
  }

  void Hide() {
    if (hwnd_ && IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_HIDE);
    visible_ = false;
  }

  void ShowText(const std::wstring& text,
                const weasel::UIStyle& style,
                const RECT& panel_rc,
                bool panel_visible,
                const RECT& input_rc) {
    if (!hwnd_) return;
    if (text.empty()) {
      Hide();
      return;
    }
    int dpi = 96;
    HMONITOR monw = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (monw) {
      UINT dx = 96, dy = 96;
      if (SUCCEEDED(GetDpiForMonitor(monw, MDT_EFFECTIVE_DPI, &dx, &dy)) &&
          dx > 0)
        dpi = (int)dx;
    }
    if (dpi_ != dpi || !has_style_ || !font_ || style_ != style) {
      dpi_ = dpi;
      style_ = style;
      has_style_ = true;
      if (font_) {
        delete font_;
        font_ = nullptr;
      }
      font_ = CloudHintBuildFont(style_.font_face, style_.font_point, dpi_);
    }
    text_ = text;
    const double scale = dpi_ / 96.0;
    auto S = [&](int v) { return (int)std::lround((double)v * scale); };
    const int margin_x = std::max(1, std::abs(S(style_.margin_x)));
    const int margin_y = std::max(1, std::abs(S(style_.margin_y)));
    const int border = std::max(0, S(style_.border));
    const int shadow_radius = std::max(0, S(style_.shadow_radius));
    const int shadow_ox = S(style_.shadow_offset_x);
    const int shadow_oy = S(style_.shadow_offset_y);
    int offset_x = 0, offset_y = 0;
    if (shadow_radius != 0) {
      offset_x = std::abs(shadow_ox) + shadow_radius * 2;
      offset_y = std::abs(shadow_oy) + shadow_radius * 2;
      if (shadow_ox != 0 || shadow_oy != 0) {
        offset_x -= shadow_radius / 2;
        offset_y -= shadow_radius / 2;
      }
    }
    offset_x += border * 2;
    offset_y += border * 2;
    offset_x_ = offset_x;
    offset_y_ = offset_y;

    int tw = 0, th = 0;
    if (font_ && !text_.empty()) CloudHintMeasure(font_, text_, &tw, &th);
    const int max_w = (int)std::lround(520.0 * scale);
    if (tw + margin_x * 2 > max_w) tw = std::max(0, max_w - margin_x * 2);
    if (th <= 0)
      th = (int)std::ceil(
          (double)(style_.font_point > 0 ? style_.font_point : 12) * dpi_ /
          72.0);
    int inner_w = tw + margin_x * 2;
    const int min_w = std::abs(S(style_.min_width));
    if (min_w > 0 && inner_w < min_w) inner_w = min_w;
    int inner_h = th + margin_y * 2;
    const int min_h = std::abs(S(style_.min_height));
    if (min_h > 0 && inner_h < min_h) inner_h = min_h;
    const int box_w = inner_w + offset_x * 2;
    const int box_h = inner_h + offset_y * 2;
    content_rc_ = CRect(offset_x, offset_y, box_w - offset_x, box_h - offset_y);
    win_w_ = box_w;
    win_h_ = box_h;

    // 锚定：候选窗可见 → 紧贴候选窗下/上沿；否则退到光标矩形下方。
    RECT work{};
    HMONITOR mon = MonitorFromRect(panel_visible ? &panel_rc : &input_rc,
                                   MONITOR_DEFAULTTONEAREST);
    if (mon) {
      MONITORINFO mi = {sizeof(MONITORINFO)};
      if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
    }
    if (work.right <= work.left || work.bottom <= work.top) {
      Hide();
      return;
    }
    const int gap = (int)std::lround(4 * scale);
    const int cw = box_w - offset_x * 2;
    const int ch = win_h_ - offset_y * 2;
    int cx = panel_visible ? panel_rc.left : input_rc.left;
    int cy = panel_visible ? panel_rc.bottom + gap : input_rc.bottom + gap;
    if (cy + ch > work.bottom) {
      cy = (panel_visible ? panel_rc.top : input_rc.top) - gap - ch;
    }
    if (cx + cw > work.right) cx = work.right - cw;
    if (cx < work.left) cx = work.left;
    if (cy < work.top) cy = work.top;
    const int wx = cx - offset_x;
    const int wy = cy - offset_y;
    SetWindowPos(hwnd_, HWND_TOPMOST, wx, wy, box_w, win_h_,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
    Render();
  }

 private:
  static LRESULT CALLBACK WndProc(HWND hwnd,
                                  UINT msg,
                                  WPARAM wParam,
                                  LPARAM lParam) {
    CloudHintWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
      auto cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
      self = reinterpret_cast<CloudHintWindow*>(cs->lpCreateParams);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
      if (self) self->hwnd_ = hwnd;
    } else {
      self = reinterpret_cast<CloudHintWindow*>(
          GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
    switch (msg) {
      case WM_ERASEBKGND:
        return 1;
      case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
      case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
      }
      default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
  }

  static void CloudHintMeasure(Gdiplus::Font* font,
                               const std::wstring& text,
                               int* w,
                               int* h) {
    Gdiplus::Bitmap bmp(1, 1, PixelFormat32bppPARGB);
    Gdiplus::Graphics g(&bmp);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    fmt.SetFormatFlags(fmt.GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap |
                       Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    Gdiplus::RectF box;
    g.MeasureString(text.c_str(), (INT)text.size(), font, Gdiplus::PointF(0, 0),
                    &fmt, &box);
    *w = (int)std::ceil(box.Width);
    *h = (int)std::ceil(box.Height);
  }

  void DrawBack(Gdiplus::Graphics& g) {
    CRect rc = content_rc_;
    const double scale = dpi_ / 96.0;
    const int radius = std::max(
        0, (int)std::lround((double)std::max(0, style_.round_corner_ex) * scale));
    const int border = std::max(
        0, (int)std::lround((double)std::max(0, style_.border) * scale));
    const int blur_rad = std::max(
        0, (int)std::lround((double)std::max(0, style_.shadow_radius) * scale));
    if (blur_rad > 0 && !CloudHintColorTransparent(style_.shadow_color)) {
      const int ox =
          (int)std::lround((double)style_.shadow_offset_x * scale);
      const int oy =
          (int)std::lround((double)style_.shadow_offset_y * scale);
      CRect srect(offset_x_ + ox, offset_y_ + oy,
                  rc.Width() + offset_x_ + ox,
                  rc.Height() + offset_y_ + oy);
      const int bw = rc.Width() + offset_x_ * 2;
      const int bh = rc.Height() + offset_y_ * 2;
      Gdiplus::Bitmap* shadow_bmp =
          new Gdiplus::Bitmap(bw, bh, PixelFormat32bppPARGB);
      {
        Gdiplus::Graphics gs(shadow_bmp);
        gs.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        const int alpha = (int)((style_.shadow_color >> 24) & 0xff);
        const BYTE r = (BYTE)GetRValue(style_.shadow_color);
        const BYTE gg = (BYTE)GetGValue(style_.shadow_color);
        const BYTE b = (BYTE)GetBValue(style_.shadow_color);
        Gdiplus::Color shadow_color =
            Gdiplus::Color::MakeARGB((BYTE)alpha, r, gg, b);
        if (ox != 0 || oy != 0) {
          GraphicsRoundRectPath shadow_path(srect, radius);
          Gdiplus::SolidBrush shadow_brush(shadow_color);
          gs.FillPath(&shadow_brush, &shadow_path);
        } else {
          const int step = alpha / blur_rad / 2;
          Gdiplus::Pen pen_shadow(shadow_color, 1.0f);
          CRect rr = srect;
          for (int i = 0; i < blur_rad; ++i) {
            GraphicsRoundRectPath round_path(rr, radius + 1 + i);
            gs.DrawPath(&pen_shadow, &round_path);
            const int a2 = alpha - i * step;
            shadow_color =
                Gdiplus::Color::MakeARGB((BYTE)(a2 < 0 ? 0 : a2), r, gg, b);
            pen_shadow.SetColor(shadow_color);
            rr.InflateRect(1, 1);
          }
        }
      }
      DoGaussianBlur(shadow_bmp, (float)blur_rad, (float)blur_rad);
      g.DrawImage(shadow_bmp, rc.left - offset_x_, rc.top - offset_y_);
      delete shadow_bmp;
    }
    GraphicsRoundRectPath bg_path(rc, radius);
    if (!CloudHintColorTransparent(style_.back_color)) {
      Gdiplus::SolidBrush bg(CloudHintColor(style_.back_color));
      g.FillPath(&bg, &bg_path);
    }
    if (border > 0 && !CloudHintColorTransparent(style_.border_color)) {
      Gdiplus::Pen pen(CloudHintColor(style_.border_color),
                       (Gdiplus::REAL)border);
      g.DrawPath(&pen, &bg_path);
    }
  }

  void DrawTextContent(Gdiplus::Graphics& g) {
    if (!font_) return;
    const double scale = dpi_ / 96.0;
    const int margin_x = std::max(
        0, (int)std::lround((double)std::abs(style_.margin_x) * scale));
    const int margin_y = std::max(
        0, (int)std::lround((double)std::abs(style_.margin_y) * scale));
    Gdiplus::RectF tr((Gdiplus::REAL)(content_rc_.left + margin_x),
                      (Gdiplus::REAL)(content_rc_.top + margin_y),
                      (Gdiplus::REAL)std::max(0, content_rc_.Width() -
                                                     margin_x * 2),
                      (Gdiplus::REAL)std::max(0, content_rc_.Height() -
                                                     margin_y * 2));
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    fmt.SetFormatFlags(fmt.GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap |
                       Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    fmt.SetAlignment(Gdiplus::StringAlignmentNear);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    int tc = style_.candidate_text_color;
    if (CloudHintColorTransparent(tc)) tc = style_.text_color;
    Gdiplus::SolidBrush brush(CloudHintColor(tc));
    g.DrawString(text_.c_str(), (INT)text_.size(), font_, tr, &fmt, &brush);
  }

  void Render() {
    if (!hwnd_ || win_w_ <= 0 || win_h_ <= 0) return;
    HDC screen = ::GetDC(nullptr);
    if (!screen) return;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = win_w_;
    bmi.bmiHeader.biHeight = -win_h_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hbmp =
        CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbmp || !bits) {
      if (hbmp) DeleteObject(hbmp);
      ::ReleaseDC(nullptr, screen);
      return;
    }
    memset(bits, 0, (size_t)win_w_ * win_h_ * 4);
    HDC memdc = CreateCompatibleDC(screen);
    HGDIOBJ old = SelectObject(memdc, hbmp);
    {
      Gdiplus::Bitmap bmp(win_w_, win_h_, win_w_ * 4, PixelFormat32bppPARGB,
                          (BYTE*)bits);
      Gdiplus::Graphics g(&bmp);
      g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
      g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
      g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
      g.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
      DrawBack(g);
      DrawTextContent(g);
    }
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 0xFF, AC_SRC_ALPHA};
    POINT src{0, 0};
    // 必须显式传 dst/size：分层窗创建时表面 0x0，SetWindowPos 不改变分层表面，
    // 传 NULL 会返回 TRUE 但什么也不显示（2026-12-16 实测）。
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    POINT dst{wr.left, wr.top};
    SIZE sz{win_w_, win_h_};
    UpdateLayeredWindow(hwnd_, screen, &dst, &sz, memdc, &src, 0, &bf,
                        ULW_ALPHA);
    SelectObject(memdc, old);
    DeleteDC(memdc);
    DeleteObject(hbmp);
    ::ReleaseDC(nullptr, screen);
  }

  HWND hwnd_ = nullptr;
  Gdiplus::Font* font_ = nullptr;
  weasel::UIStyle style_{};
  bool has_style_ = false;
  int dpi_ = 96;
  std::wstring text_;
  bool visible_ = false;
  int win_w_ = 0;
  int win_h_ = 0;
  int offset_x_ = 0;
  int offset_y_ = 0;
  CRect content_rc_{};
};

class weasel::UIImpl {
 public:
  WeaselPanel panel;
  CloudHintWindow cloud;
  Context& ctx;
  Status& status;
  weasel::UIStyle& style;
  RECT input_rc{};

  UIImpl(weasel::UI& ui)
      : panel(ui),
        ctx(ui.ctx()),
        status(ui.status()),
        style(ui.style()),
        shown(false) {}
  ~UIImpl() {}
  void Refresh() {
    if (!panel.IsWindow())
      return;
    if (timer) {
      Hide();
      KillTimer(panel.m_hWnd, AUTOHIDE_TIMER);
      timer = 0;
    }
    panel.Refresh();
    UpdateCloudHint();
  }
  void UpdateCloudHint() {
    if (!cloud_ok) return;
    if (ctx.cloud_state == 0 || !status.composing) {
      cloud.Hide();
      return;
    }
    std::wstring text;
    if (ctx.cloud_state == 1) {
      text = L"⟳ 精算中…";
    } else if (ctx.cloud_state == 2 && !ctx.cloud_text.empty()) {
      if (!ctx.cinfo.candies.empty() &&
          ctx.cinfo.candies[0].str == ctx.cloud_text) {
        cloud.Hide();
        return;
      }
      const std::wstring key =
          ctx.cloud_key.empty() ? std::wstring(L"`") : ctx.cloud_key;
      text = key + L" 精算：" + ctx.cloud_text;
    } else {
      cloud.Hide();
      return;
    }
    RECT prc{};
    bool pvis = false;
    if (panel.IsWindow() && panel.IsWindowVisible()) {
      // 锚定到候选框可见区域（布局 content rect），不能用窗口矩形——分层窗
      // 四周带阴影/边框外边距（offsetX/offsetY），直接贴窗口矩形会左/上偏。
      pvis = panel.GetContentRect(&prc);
      if (!pvis) {
        GetWindowRect(panel.m_hWnd, &prc);
        pvis = prc.right > prc.left && prc.bottom > prc.top;
      }
    }
    if (!pvis && (input_rc.right <= input_rc.left ||
                  input_rc.bottom <= input_rc.top)) {
      cloud.Hide();
      return;
    }
    cloud.ShowText(text, style, prc, pvis, input_rc);
  }
  void Show();
  void Hide();
  void ShowWithTimeout(size_t millisec);
  bool IsShown() const { return shown; }

  static VOID CALLBACK OnTimer(_In_ HWND hwnd,
                               _In_ UINT uMsg,
                               _In_ UINT_PTR idEvent,
                               _In_ DWORD dwTime);
  static const int AUTOHIDE_TIMER = 20121220;
  static UINT_PTR timer;
  bool shown;
  bool cloud_ok = false;
};

UINT_PTR UIImpl::timer = 0;

void UIImpl::Show() {
  if (!panel.IsWindow())
    return;
  panel.ShowWindow(SW_SHOWNA);
  shown = true;
  if (timer) {
    KillTimer(panel.m_hWnd, AUTOHIDE_TIMER);
    timer = 0;
  }
  UpdateCloudHint();
}

void UIImpl::Hide() {
  if (!panel.IsWindow())
    return;
  panel.ShowWindow(SW_HIDE);
  cloud.Hide();
  shown = false;
  if (timer) {
    KillTimer(panel.m_hWnd, AUTOHIDE_TIMER);
    timer = 0;
  }
}

void UIImpl::ShowWithTimeout(size_t millisec) {
  if (!panel.IsWindow())
    return;
  DLOG(INFO) << "ShowWithTimeout: " << millisec;
  panel.ShowWindow(SW_SHOWNA);
  shown = true;
  SetTimer(panel.m_hWnd, AUTOHIDE_TIMER, static_cast<UINT>(millisec),
           &UIImpl::OnTimer);
  timer = UINT_PTR(this);
  UpdateCloudHint();
}
VOID CALLBACK UIImpl::OnTimer(_In_ HWND hwnd,
                              _In_ UINT uMsg,
                              _In_ UINT_PTR idEvent,
                              _In_ DWORD dwTime) {
  DLOG(INFO) << "OnTimer:";
  KillTimer(hwnd, idEvent);
  UIImpl* self = (UIImpl*)timer;
  timer = 0;
  if (self) {
    self->Hide();
    self->shown = false;
  }
}

bool UI::Create(HWND parent) {
  if (pimpl_) {
    pimpl_->panel.Create(
        parent, 0, 0, WS_POPUP,
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        0U, 0);
    pimpl_->cloud_ok = pimpl_->cloud.Create(parent);
    return true;
  }

  pimpl_ = new UIImpl(*this);
  if (!pimpl_)
    return false;

  pimpl_->panel.Create(
      parent, 0, 0, WS_POPUP,
      WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
      0U, 0);
  pimpl_->cloud_ok = pimpl_->cloud.Create(parent);
  return true;
}

void UI::Destroy(bool full) {
  if (pimpl_) {
    // destroy panel
    if (pimpl_->panel.IsWindow()) {
      pimpl_->panel.DestroyWindow();
    }
    pimpl_->cloud.Destroy();
    pimpl_->cloud_ok = false;
    if (full) {
      delete pimpl_;
      pimpl_ = 0;
      pDWR.reset();
    }
  }
}

bool UI::GetIsReposition() {
  if (pimpl_)
    return pimpl_->panel.GetIsReposition();
  else
    return false;
}

void UI::Show() {
  if (pimpl_) {
    pimpl_->Show();
  }
}

void UI::Hide() {
  if (pimpl_) {
    pimpl_->Hide();
  }
}

void UI::ShowWithTimeout(size_t millisec) {
  if (pimpl_) {
    pimpl_->ShowWithTimeout(millisec);
  }
}

bool UI::IsCountingDown() const {
  return pimpl_ && pimpl_->timer != 0;
}

bool UI::IsShown() const {
  return pimpl_ && pimpl_->IsShown();
}

void UI::Refresh() {
  if (pimpl_) {
    pimpl_->Refresh();
  }
}

void UI::UpdateInputPosition(RECT const& rc) {
  if (pimpl_ && pimpl_->panel.IsWindow()) {
    pimpl_->input_rc = rc;
    pimpl_->panel.MoveTo(rc);
    pimpl_->UpdateCloudHint();
  }
}

void UI::Update(const Context& ctx, const Status& status) {
  if (ctx_ == ctx && status_ == status)
    return;
  ctx_ = ctx;
  status_ = status;
  if (style_.candidate_abbreviate_length > 0) {
    for (auto& c : ctx_.cinfo.candies) {
      if (c.str.length() > (size_t)style_.candidate_abbreviate_length) {
        c.str =
            c.str.substr(0, (size_t)style_.candidate_abbreviate_length - 1) +
            L"..." + c.str.substr(c.str.length() - 1);
      }
    }
  }
  Refresh();
}
