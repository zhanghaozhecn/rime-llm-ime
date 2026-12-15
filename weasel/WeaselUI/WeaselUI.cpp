#include "stdafx.h"
#include <WeaselUI.h>
#include "WeaselPanel.h"
#include <ShellScalingApi.h>

using namespace weasel;

// 自动精算提示条（2026-12-15）：独立顶层小窗，不占常规候选框。只显示
// 「计算中」/「键 精算：句」两类状态；不抢焦点、不可点击（WS_EX_TRANSPARENT）。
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
            WS_EX_TRANSPARENT,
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
      DeleteObject(font_);
      font_ = nullptr;
    }
  }

  void Hide() {
    if (hwnd_ && IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_HIDE);
    visible_ = false;
  }

  void ShowText(const std::wstring& text,
                const RECT& panel_rc,
                bool panel_visible,
                const RECT& input_rc) {
    if (!hwnd_) return;
    if (text.empty()) {
      Hide();
      return;
    }
    if (text != text_) {
      text_ = text;
      font_ = EnsureFont();
    }
    int dpi = 96;
    HMONITOR monw = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (monw) {
      UINT dx = 96, dy = 96;
      if (SUCCEEDED(GetDpiForMonitor(monw, MDT_EFFECTIVE_DPI, &dx, &dy)) &&
          dx > 0)
        dpi = (int)dx;
    }
    const double scale = dpi / 96.0;

    const int pad_x = (int)(10 * scale);
    const int pad_y = (int)(5 * scale);
    const int max_w = (int)(520 * scale);
    HDC hdc = GetDC(hwnd_);
    HFONT old = (HFONT)SelectObject(hdc, font_);
    RECT calc{0, 0, 0, 0};
    DrawTextW(hdc, text_.c_str(), (int)text_.size(), &calc,
              DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    TEXTMETRICW tm{};
    GetTextMetricsW(hdc, &tm);
    SelectObject(hdc, old);
    ReleaseDC(hwnd_, hdc);
    int content_w = (int)(calc.right - calc.left);
    int height = tm.tmHeight + pad_y * 2;
    int width = content_w + pad_x * 2;
    if (width > max_w) width = max_w;
    if (width < (int)(60 * scale)) width = (int)(60 * scale);

    // 锚定：候选窗可见 → 紧贴候选窗下/上沿；否则退到光标矩形下方。
    RECT work{};
    HMONITOR mon = MonitorFromRect(panel_visible ? &panel_rc : &input_rc,
                                   MONITOR_DEFAULTTONEAREST);
    if (mon) {
      MONITORINFO mi = {sizeof(MONITORINFO)};
      if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
    }
    int x = panel_visible ? panel_rc.left : input_rc.left;
    int y = panel_visible ? panel_rc.bottom + (int)(4 * scale)
                          : input_rc.bottom + (int)(4 * scale);
    if (y + height > work.bottom && work.bottom > work.top) {
      y = (panel_visible ? panel_rc.top : input_rc.top) - height -
          (int)(4 * scale);
    }
    if (x < work.left) x = work.left;
    if (work.right > work.left && x + width > work.right)
      x = work.right - width;
    if (y < work.top) y = work.top;
    if (work.right <= work.left || work.bottom <= work.top) {
      // 无有效工作区（远程/异常）：退化为不显示，避免乱飞。
      Hide();
      return;
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, width, height,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
    InvalidateRect(hwnd_, nullptr, TRUE);
    UpdateWindow(hwnd_);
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
        HDC hdc = BeginPaint(hwnd, &ps);
        self->Paint(hdc);
        EndPaint(hwnd, &ps);
        return 0;
      }
      default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
  }

  HFONT EnsureFont() {
    if (font_) return font_;
    NONCLIENTMETRICSW ncm{sizeof(NONCLIENTMETRICSW)};
    int pt = 9;
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
      pt = ncm.lfMessageFont.lfHeight;
    else
      pt = -12;
    font_ = CreateFontW(pt, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                        DEFAULT_PITCH | FF_DONTCARE, nullptr);
    return font_;
  }

  void Paint(HDC hdc) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    HBRUSH bg = CreateSolidBrush(GetSysColor(COLOR_INFOBK));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_3DSHADOW));
    HPEN old_pen = (HPEN)SelectObject(hdc, pen);
    HBRUSH old_brush = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
    HFONT old = (HFONT)SelectObject(hdc, font_ ? font_ : EnsureFont());
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, GetSysColor(COLOR_INFOTEXT));
    RECT tr = rc;
    tr.left += 10;
    tr.right -= 10;
    DrawTextW(hdc, text_.c_str(), (int)text_.size(), &tr,
              DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, old);
  }

  HWND hwnd_ = nullptr;
  HFONT font_ = nullptr;
  std::wstring text_;
  bool visible_ = false;
};

class weasel::UIImpl {
 public:
  WeaselPanel panel;
  CloudHintWindow cloud;
  Context& ctx;
  Status& status;
  RECT input_rc{};

  UIImpl(weasel::UI& ui)
      : panel(ui),
        ctx(ui.ctx()),
        status(ui.status()),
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
    bool pvis = panel.IsWindow() && panel.IsWindowVisible();
    if (pvis) GetWindowRect(panel.m_hWnd, &prc);
    if (!pvis && (input_rc.right <= input_rc.left ||
                  input_rc.bottom <= input_rc.top)) {
      cloud.Hide();
      return;
    }
    cloud.ShowText(text, prc, pvis, input_rc);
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
