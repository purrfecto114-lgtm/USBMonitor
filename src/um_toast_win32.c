/* Win32 drawing and input for the platform-neutral panel. */
#include "um_toast_ui.h"
#include "um_toast_win32.h"

#ifndef UM_WIN32_SHIM
#include <windows.h>
#include <shellapi.h>
#else
#include "win32_shim.h"     /* 仅用于 Linux 上的仿真测试与 SVG 快照 */
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 旧版 mingw-w64 头文件没有 TOUCHEVENTF_CANCEL（真 SDK 的 winuser.h 有）；
 * 值 0x0080 按 MSDN TOUCHEVENTF_* 定义补齐。 */
#ifndef TOUCHEVENTF_CANCEL
#define TOUCHEVENTF_CANCEL 0x0080
#endif

/* ------------------------------------------------------------------ 动作 -- */

/* um_toast_action / um_toast_cb / um_toast_win 见 um_toast_win32.h */

/* ------------------------------------------------------------------ 窗口 -- */

#define UM_TIMER_TICK      1
#define UM_TIMER_FADE      2
#define UM_TIMER_LONGPRESS 3
#define UM_TIMER_ANIM      4
#define UM_TICK_MS         100
#define UM_FADE_STEP       34
#define UM_LONGPRESS_MS    550
#define UM_ANIM_MS         160
#define UM_TOUCH_SYNTH_MS  500    /* 抬手后合成鼠标消息的抑制窗口 */
#define UM_TOUCH_SLOP_PX   8      /* 触摸位移判动阈值 */
#define UM_UI_TEXT_LINE_H  22     /* 文本盒行高（设计 px） */

/* 行右键菜单命令 ID（TrackPopupMenu 返回值）。 */
enum { UM_ROWMENU_OPEN = 1, UM_ROWMENU_REVEAL, UM_ROWMENU_COPY, UM_ROWMENU_EJECT };

struct um_toast_win {
    HWND             hwnd;
    HMONITOR         monitor;
    um_toast_model   model;
    um_toast_state   state;
    um_theme         theme;
    int              width, height;     /* 设计空间（96DPI）像素 */
    int              dpi;
    int              above_px, slot;
    int              font_dpi;
    HFONT            fonts[5];
    double           fit;              /* 工作区钳制因子（0.05..1.0） */
    int              topmost;
    int              tracking;          /* TrackMouseEvent 已注册 */
    int              alpha;             /* 0..255 淡入 */
    um_toast_cb      cb;
    void            *user;

    /* 触摸：只跟踪第一根手指（面板不是多点手势界面）。 */
    int              touch_active;
    DWORD            touch_id;
    int              touch_x, touch_y;  /* 按下点（逻辑坐标） */
    int              touch_last_y;
    int              touch_moved;
    int              touch_long_fired;
    int              touch_scrolling;
    DWORD            touch_up_tick;     /* 最近一次 WM_TOUCH UP 时刻（抑制窗口） */
    int              touch_ever_seen;   /* 本窗口收到过 WM_TOUCH DOWN 才算走过触摸会话 */

    /* 展开/收起高度缓动（真 Win32；shim 测试保持瞬时）。 */
    int              anim_from, anim_to, anim_start, animating;
};

static HINSTANCE g_hinst;              /* um_toast_win_init 设定一次 */

/* 文本绘制的签名差异：Windows 要 LPCWSTR(16 位)，shim 用显式 uint16_t。 */
#ifndef UM_WIN32_SHIM
#define UM_TXT(x) ((LPCWSTR)(x))
#else
#define UM_TXT(x) ((const uint16_t *)(x))
#endif

static const wchar_t *g_class = L"usbmonToast2";

/* ------------------------------------------------------------ 小工具 ------ */

/* 物理像素 = 设计空间值 x (dpi/96) x fit。布局、字体、圆角、命中测试共用
 * 同一个因子，所以缩放不会让布局错位（2.4.0 的根因：字号与坐标用
 * w->dpi，但窗口物理尺寸在 create 时就按设计空间写死了）。 */
static double ui_factor(const struct um_toast_win *w)
{
    double f = w->dpi / 96.0;
    if (w->fit > 0.01 && w->fit < 1.0) f *= w->fit;
    return f;
}

static int ui_scale(const struct um_toast_win *w, int v)
{
    return (int)(v * ui_factor(w) + 0.5);
}

/* 物理 -> 设计空间（鼠标坐标）：与 ui_scale 同一因子。 */
static int to_logical(const struct um_toast_win *w, int phys)
{
    double f = ui_factor(w);
    return (f < 0.01) ? phys : (int)(phys / f);
}

/* 触摸被系统“提升”成鼠标消息时，GetMessageExtraInfo 的签名是 0xFF5157xx。
 * 不忽略它们的话，一次轻点会先走 WM_TOUCH 再走 WM_LBUTTONUP，动作触发
 * 两次（按钮还会闪两下）。 */
static int is_touch_mouse(void)
{
#ifndef UM_WIN32_SHIM
    return ((ULONG_PTR)GetMessageExtraInfo() & 0xFFFFFF00UL) == 0xFF515700UL;
#else
    return shim_get_extra_info() != 0;
#endif
}

/* 触摸签名的合成鼠标消息只该在“确实走过 WM_TOUCH 会话”时丢弃：活动会话
 * 中，或抬手后 500ms 缓冲内（防止 WM_TOUCH 已触发动作后，尾随的合成
 * WM_LBUTTONUP 再触发一次）。触控笔 / 远程桌面 / 触摸注册失败的回退路径
 * 没有 WM_TOUCH——这些合成鼠标消息是唯一输入入口，无条件丢弃会让触摸屏
 * 上（尤其用笔点时）所有按钮都点不动。 */
static int suppress_synth_mouse(const struct um_toast_win *w)
{
    if (!is_touch_mouse()) return 0;
    if (!w->touch_ever_seen) return 0;
    if (w->touch_active) return 1;
    return (DWORD)(GetTickCount() - w->touch_up_tick) < UM_TOUCH_SYNTH_MS;
}

/* 传给 make_font 的 DPI：等价于把字号直接乘 ui_factor，避免两套取整。 */
static int ui_font_dpi(const struct um_toast_win *w)
{
    int v = (int)(ui_factor(w) * 96.0 + 0.5);
    return (v < 16) ? 96 : v;
}

static COLORREF cref(unsigned long rgb)
{
    return (COLORREF)(((rgb & 0xFF) << 16) | (rgb & 0x00FF00) |
                      ((rgb >> 16) & 0xFF));
}

static HFONT make_font(int px, int dpi, int bold, const wchar_t *face)
{
    return CreateFontW(-MulDiv(px, dpi, 96), 0, 0, 0,
                       bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, face);
}

static const wchar_t *font_face(void)
{
    /* 中文优先：Segoe UI 无 CJK 字形时系统会回退，这里显式给 YaHei UI。 */
    return L"Microsoft YaHei UI";
}

/* 96DPI 基准字号/字重（UM_F_* 顺序）。suggest_width 与 make_font 共用
 * 这两张表——原先两处独立魔数（16/12/13 vs 16/13/12/13/13），改字号
 * 会漏同步。 */
static const int UM_FONT_PX[UM_F_ROWTITLE + 1]   = { 16, 13, 12, 13, 13 };
static const int UM_FONT_BOLD[UM_F_ROWTITLE + 1] = {  1,  0,  0,  1,  1 };

/* 与 1.1.1 usb_svg() 同构的 USB 图标：外壳 + trident + 右下角状态角标。
 * 2.6.7：几何来自 um_ui_usb_icon_geometry（共享锚点 + 左右镜像 + 笔宽
 * 随 DPI 缩放）。旧的独立百分比截断（"w*43/100" 对 "w*47/100"）在图标
 * 宽度随 DPI 变化时把分叉线与杆件错开 1-2px —— 用户看到的“不同 DPI
 * 图标撕裂”。 */
static void draw_usb_icon(HDC hdc, int x, int y, int w, int h,
                          const char *status, unsigned long badge_rgb,
                          unsigned long fg_rgb, int theme_light)
{
    /* 浅色主题不能沿用暗色壳体（会像一块深色补丁）。 */
    unsigned long shell_c  = theme_light ? 0xdfe8f4 : 0x2d3746;
    unsigned long socket_c = theme_light ? 0xf7fafd : 0x3d4a5c;
    unsigned long pen_c    = theme_light ? 0xb9c9dc : 0x55708f;
    um_icon_geom g;
    HBRUSH shell, socket, badge, light;
    HPEN   pen, mark, oldp;
    HBRUSH oldb;
    int add = (status && strcmp(status, "add") == 0);
    int rm  = (status && (strcmp(status, "remove") == 0 ||
                          strcmp(status, "error") == 0));

    um_ui_usb_icon_geometry(x, y, w, h, &g);
    shell  = CreateSolidBrush(cref(shell_c));
    socket = CreateSolidBrush(cref(socket_c));
    badge  = CreateSolidBrush(cref(badge_rgb));
    light  = CreateSolidBrush(cref(fg_rgb));
    pen    = CreatePen(PS_SOLID, g.pen_w, cref(pen_c));
    mark   = CreatePen(PS_SOLID, g.mark_w, cref(0xffffff));

    oldb = (HBRUSH)SelectObject(hdc, socket);
    oldp = (HPEN)SelectObject(hdc, pen);
    RoundRect(hdc, g.socket_x, g.socket_y,
              g.socket_x + g.socket_w, g.socket_y + g.socket_h,
              g.socket_r, g.socket_r);
    SelectObject(hdc, light);
    Rectangle(hdc, g.slot_x[0], g.slot_y,
              g.slot_x[0] + g.slot_w, g.slot_y + g.slot_h);
    Rectangle(hdc, g.slot_x[1], g.slot_y,
              g.slot_x[1] + g.slot_w, g.slot_y + g.slot_h);

    SelectObject(hdc, shell);
    RoundRect(hdc, g.shell_x, g.shell_y,
              g.shell_x + g.shell_w, g.shell_y + g.shell_h,
              g.shell_r, g.shell_r);

    /* trident：竖 + 横 + 两条向下的分叉（分叉端点与杆件角点共享锚点，
     * 任意尺寸下构造性无缝） */
    SelectObject(hdc, light);
    Rectangle(hdc, g.stem_x, g.stem_y,
              g.stem_x + g.stem_w, g.stem_y + g.stem_h);
    Rectangle(hdc, g.bar_x, g.bar_y,
              g.bar_x + g.bar_w, g.bar_y + g.bar_h);
    {
        /* 叉笔：命名创建、用完即删（原来 SelectObject(CreatePen(...)) 的写法
         * 每次泄漏 1 个 HPEN，长会话会耗尽 GDI 句柄配额） */
        HPEN fork = CreatePen(PS_SOLID, g.fork_w, cref(fg_rgb));
        HPEN prev = (HPEN)SelectObject(hdc, fork);
        MoveToEx(hdc, g.fork[0][0], g.fork[0][1], NULL);
        LineTo(hdc, g.fork[0][2], g.fork[0][3]);
        MoveToEx(hdc, g.fork[1][0], g.fork[1][1], NULL);
        LineTo(hdc, g.fork[1][2], g.fork[1][3]);
        SelectObject(hdc, prev);
        DeleteObject(fork);
    }
    SelectObject(hdc, oldp);

    /* 角标：只有"接入/移除/错误"才画（原型里普通设备是纯图标，2.6.3） */
    if (add || rm) {
        SelectObject(hdc, badge);
        Ellipse(hdc, g.badge_x, g.badge_y,
                g.badge_x + g.badge_w, g.badge_y + g.badge_h);
        SelectObject(hdc, mark);
        if (add) {
            MoveToEx(hdc, x + w * 71 / 100, y + h * 76 / 100, NULL);
            LineTo(hdc, x + w * 78 / 100, y + h * 83 / 100);
            LineTo(hdc, x + w * 90 / 100, y + h * 68 / 100);
        } else {
            MoveToEx(hdc, x + w * 72 / 100, y + h * 70 / 100, NULL);
            LineTo(hdc, x + w * 89 / 100, y + h * 88 / 100);
            MoveToEx(hdc, x + w * 89 / 100, y + h * 70 / 100, NULL);
            LineTo(hdc, x + w * 72 / 100, y + h * 88 / 100);
        }
        SelectObject(hdc, oldp);
    }
    SelectObject(hdc, oldb);
    DeleteObject(shell); DeleteObject(socket); DeleteObject(badge);
    DeleteObject(light); DeleteObject(pen); DeleteObject(mark);
}

/* ------------------------------------------------------------- 绘制 ------- */

static void paint_toast(struct um_toast_win *w, HDC hdc)
{
    um_drawlist dl;
    HFONT old_font;
    HDC   mem;
    HBITMAP bmp, old_bmp;
    int pw = ui_scale(w, w->width), ph = ui_scale(w, w->height);
    int i, dpi = ui_font_dpi(w);

    mem = CreateCompatibleDC(hdc);
    bmp = mem ? CreateCompatibleBitmap(hdc, pw, ph) : NULL;
    old_bmp = bmp ? (HBITMAP)SelectObject(mem, bmp) : NULL;
    if (!bmp) {
        if (mem) DeleteDC(mem);
        mem = hdc;
    }

    um_toast_layout(&w->model, &w->state, &w->theme,
                    w->width, w->height, &dl);

    if (w->font_dpi != dpi) {
        /* 96DPI 基准字号/字重见 UM_FONT_PX / UM_FONT_BOLD。 */
        for (i = 0; i <= UM_F_ROWTITLE; i++) if (w->fonts[i]) DeleteObject(w->fonts[i]);
        for (i = 0; i <= UM_F_ROWTITLE; i++)
            w->fonts[i] = make_font(UM_FONT_PX[i], dpi, UM_FONT_BOLD[i], font_face());
        w->font_dpi = dpi;
    }
    old_font = (HFONT)SelectObject(mem, w->fonts[UM_F_BODY]);
    SetBkMode(mem, TRANSPARENT);

    for (i = 0; i < dl.n; i++) {
        const um_draw *d = &dl.items[i];
        int x = ui_scale(w, d->x), y = ui_scale(w, d->y);
        int ww = ui_scale(w, d->w), hh = ui_scale(w, d->h);

        switch (d->kind) {
        case UM_D_RECT: {
            RECT rc;
            HBRUSH br = CreateSolidBrush(cref(d->color));
            rc.left = x; rc.top = y; rc.right = x + ww; rc.bottom = y + hh;
            FillRect(mem, &rc, br);
            DeleteObject(br);
            break;
        }
        case UM_D_ROUNDRECT: {
            int r = ui_scale(w, d->radius);
            HBRUSH br;
            HPEN pen;
            if (d->stroke) {
                /* NULL_BRUSH：真 Win32 的 stock object（=5，wingdi.h），
                 * 原来写成 shim 专有的 NULL_BRUSH_OBJ，真机编译必失败 */
                br = (HBRUSH)GetStockObject(NULL_BRUSH);
                pen = CreatePen(PS_SOLID, 1, cref(d->color));
            } else {
                br = CreateSolidBrush(cref(d->color));
                pen = CreatePen(PS_SOLID, 1, cref(d->color));
            }
            {
                HBRUSH ob = (HBRUSH)SelectObject(mem, br);
                HPEN op = (HPEN)SelectObject(mem, pen);
                RoundRect(mem, x, y, x + ww, y + hh, r, r);
                SelectObject(mem, ob);
                SelectObject(mem, op);
            }
            if (!d->stroke) DeleteObject(br);
            DeleteObject(pen);
            break;
        }
        case UM_D_LINE: {
            int lw = ui_scale(w, d->stroke > 0 ? d->stroke : 1);
            HPEN lp = CreatePen(PS_SOLID, lw, cref(d->color));
            HPEN op = (HPEN)SelectObject(mem, lp);
            MoveToEx(mem, x, y, NULL);
            LineTo(mem, x + ww, y + hh);
            SelectObject(mem, op);
            DeleteObject(lp);
            break;
        }
        case UM_D_TEXT: {
            uint16_t wt[UM_UI_MAX_TEXT + 1];
            int wt_len;
            RECT rc;
            UINT fmt = DT_SINGLELINE | DT_NOPREFIX;
            /* 真正的 UTF-8 → UTF-16 解码。原来是逐字节 cast，中文会变
             * 成 "è®¾" 这类乱码（"设" 的 E8 AE BE 被当成三个拉丁码点）。
             * 显式传码元数而不是 -1：即使文本被截断也不依赖终止符，绘制端
             * 永远不会越过缓冲区读内存（超长设备名的兜底）。 */
            wt_len = um_ui_utf8_to_utf16(d->text, wt, UM_UI_MAX_TEXT + 1);
            if (wt_len < 0) wt_len = 0;
            if (wt_len > UM_UI_MAX_TEXT) wt_len = UM_UI_MAX_TEXT;
            SelectObject(mem, w->fonts[d->font]);
            SetTextColor(mem, cref(d->color));
            rc.left = x; rc.top = y;
            rc.right = x + ww; rc.bottom = y + ui_scale(w, UM_UI_TEXT_LINE_H);
            if (rc.right < rc.left) rc.right = rc.left;
            if (d->align == UM_A_RIGHT)       fmt |= DT_RIGHT;
            else if (d->align == UM_A_CENTER) fmt |= DT_CENTER;
            else                              fmt |= DT_LEFT;
            if (d->clip) fmt |= DT_END_ELLIPSIS;
            DrawTextW(mem, UM_TXT(wt), wt_len, &rc, fmt);
            break;
        }
        case UM_D_ICON:
            draw_usb_icon(mem, x, y, ww, hh, d->text, d->color2, d->color,
                          d->theme_light);
            break;
        }
    }

    SelectObject(mem, old_font);
    if (bmp) {
        BitBlt(hdc, 0, 0, pw, ph, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old_bmp);
        DeleteObject(bmp);
        DeleteDC(mem);
    }
}

/* ------------------------------------------------------------ 菜单/动作 --- */

static void fire(struct um_toast_win *w, um_toast_action act, int row)
{
    if (w->cb) w->cb(act, row, w->user);
    /* 每次与提示框完成交互后重置自动隐藏倒计时（2.6.1）：
     * 之前的实现只在 hover 时暂停，点击动作后倒计时停在暂停值，
     * 面板会很快消失；现在存活动作一律重置为完整时长重新倒数。 */
    if (act != UM_ACT_CLOSE && act != UM_ACT_AUTOHIDE)
        um_toast_restart(&w->state);
}

static HMONITOR current_monitor(void)
{
    POINT pt;
    return GetCursorPos(&pt) ? MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST) : NULL;
}

static void monitor_workarea(HMONITOR monitor, RECT *wa)
{
    MONITORINFO info = {0};
    info.cbSize = sizeof info;
    if (monitor && GetMonitorInfoA(monitor, &info)) {
        *wa = info.rcWork;
        return;
    }
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, wa, 0)) return;
    wa->left = wa->top = 0;
    wa->right = GetSystemMetrics(SM_CXSCREEN);
    wa->bottom = GetSystemMetrics(SM_CYSCREEN);
}

static void apply_geometry_at(struct um_toast_win *w, int height)
{
    RECT wa;
    int  pw, ph, x, y;

    if (height < 1) height = 1;
    w->height = height;
    monitor_workarea(w->monitor, &wa);

    /* fit：把窗口等比钳进工作区（<=70% 宽、<=85% 高）。设计空间布局不变，
     * 只是整体缩小 —— 任何分辨率/缩放下都不会超出所在显示器，也不需要
     * 为“大屏/小屏”写两套常量。 */
    pw = (int)(w->width  * w->dpi / 96.0 + 0.5);
    ph = (int)(w->height * w->dpi / 96.0 + 0.5);
    {
        double aw = (double)(wa.right  - wa.left);
        double ah = (double)(wa.bottom - wa.top);
        double fit = 1.0;
        if (aw > 0.0 && pw > 0) { double f = 0.70 * aw / pw; if (f < fit) fit = f; }
        if (ah > 0.0 && ph > 0) { double f = 0.85 * ah / ph; if (f < fit) fit = f; }
        if (fit < 0.05) fit = 0.05;      /* 极小工作区兜底，别把窗口缩没了 */
        w->fit = fit;
    }

    {
        int max = um_toast_max_scroll(&w->model, &w->state, w->height);
        if (w->state.scroll_px > max) w->state.scroll_px = max;
    }
    pw = ui_scale(w, w->width);
    ph = ui_scale(w, w->height);
    x = wa.right  - pw - ui_scale(w, UM_UI_MARGIN);
    y = wa.bottom - ph - ui_scale(w, UM_UI_MARGIN);
    y -= w->slot * (ph + ui_scale(w, 12));
    if (w->above_px) y -= w->above_px + ui_scale(w, 12);
    if (y < wa.top + ui_scale(w, UM_UI_MARGIN)) y = wa.top + ui_scale(w, UM_UI_MARGIN);
    /* 不再钳 x/y 到 0：多屏虚拟桌面坐标可以为负，fit 已保证窗口落在所在
     * 显示器的工作区内（2.4.0 的 if (x<0) x=0 会把副屏通知弹回主屏）。 */
    SetWindowPos(w->hwnd, NULL, x, y, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
    {
        HRGN rgn = CreateRoundRectRgn(0, 0, pw + 1, ph + 1,
                                      ui_scale(w, 18), ui_scale(w, 18));
        if (rgn && !SetWindowRgn(w->hwnd, rgn, FALSE)) DeleteObject(rgn);
    }
}

static void apply_geometry(struct um_toast_win *w)
{
    apply_geometry_at(w, um_toast_measure_height(&w->model, &w->state));
}

/* 展开/收起：真 Win32 上 160ms ease-out 高度缓动；shim 测试保持瞬时
 * （测试断言的是最终几何，动画会让时序不稳定）。 */
static void animate_to_height(struct um_toast_win *w, int target)
{
#ifndef UM_WIN32_SHIM
    if (!w->hwnd || target == w->height) {
        apply_geometry_at(w, target);
        return;
    }
    w->anim_from = w->height;
    w->anim_to = target;
    w->anim_start = (int)GetTickCount();
    w->animating = 1;
    SetTimer(w->hwnd, UM_TIMER_ANIM, 16, NULL);
#else
    apply_geometry_at(w, target);
#endif
}

static void show_row_menu(struct um_toast_win *w, int row, int x, int y)
{
    HMENU m;
    POINT pt;
    int cmd, openable, ejectable;
    um_volume original;
    if (row < 0 || row >= w->model.n_rows) return;
    original = w->model.rows[row];
    openable = original.openable;
    ejectable = original.ejectable;
    if (!openable && !ejectable) return;
    m = CreatePopupMenu();
    if (!m) return;

    AppendMenuW(m, MF_STRING | (openable ? 0 : MF_GRAYED),
                UM_ROWMENU_OPEN, L"打开");
    AppendMenuW(m, MF_STRING | (openable ? 0 : MF_GRAYED),
                UM_ROWMENU_REVEAL, L"在资源管理器中显示");
    AppendMenuW(m, MF_STRING | (openable ? 0 : MF_GRAYED),
                UM_ROWMENU_COPY, L"复制路径");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (ejectable ? 0 : MF_GRAYED),
                UM_ROWMENU_EJECT, L"安全弹出");

    pt.x = ui_scale(w, x); pt.y = ui_scale(w, y);
    ClientToScreen(w->hwnd, &pt);
    /* 非前台窗口弹菜单的短板：点菜单外不会自动收起。经典修法 =
     * 弹前 SetForegroundWindow，弹后 PostMessage(WM_NULL)（Raymond Chen）。 */
    SetForegroundWindow(w->hwnd);
    cmd = (int)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                pt.x, pt.y, w->hwnd, NULL);
    PostMessageW(w->hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (row >= w->model.n_rows ||
        strcmp(original.instance_id, w->model.rows[row].instance_id) ||
        strcmp(original.path, w->model.rows[row].path) ||
        original.disk_number != w->model.rows[row].disk_number) return;
    switch (cmd) {
    case UM_ROWMENU_OPEN: fire(w, UM_ACT_OPEN_ROW, row); break;
    case UM_ROWMENU_REVEAL: fire(w, UM_ACT_REVEAL, row); break;
    case UM_ROWMENU_COPY: fire(w, UM_ACT_COPY, row); break;
    case UM_ROWMENU_EJECT: fire(w, UM_ACT_EJECT, row); break;
    default: break;
    }
}

/* “显示其他设备 / 隐藏其他设备”视图开关（2.6.3 由托盘菜单驱动）。
 * 只改视图，不触发任何动作回调——托盘侧负责持久化偏好。 */
void um_toast_win_set_show_others(um_toast_win *w, int on)
{
    int target;
    if (!w) return;
    on = on ? 1 : 0;
    if (w->state.show_others == on) return;
    w->state.show_others = on;
    w->state.scroll_px = 0;
    w->state.hover_row = -1;
    /* 显示其他设备时若列表不止一行，直接展开；隐藏时若只剩 ≤1 行，
     * 收回折叠态（折叠态只放得下 1 行，否则开关看起来毫无反应）。 */
    if (on) {
        if (um_toast_visible_count(&w->model, &w->state) > 1)
            w->state.expanded = 1;
    } else if (um_toast_visible_count(&w->model, &w->state) <= 1) {
        w->state.expanded = 0;
    }
    target = um_toast_measure_height(&w->model, &w->state);
    animate_to_height(w, target);
    InvalidateRect(w->hwnd, NULL, FALSE);
}

/* 轻点 / 鼠标点击共用：命中测试 → 动作。打开动作由宿主在回调里收起面板
 * （gui_win32.c），这样通知叠放基线能立刻按“面板已隐藏”重算。 */
static void panel_press(struct um_toast_win *w, int x, int y)
{
    um_ui_hit hit = um_toast_hit_test(&w->model, &w->state,
                                      w->width, w->height, x, y);
    int row;
    if (hit == UM_HIT_NONE) {
        /* 0 行 = 纯文字信息框：整窗即关闭区（保持 2.4.0 文本 toast
         * “点任意处消失”的语义）。有行的面板点空区仍然什么都不做。 */
        if (w->model.n_rows == 0 && !w->model.overview) fire(w, UM_ACT_CLOSE, -1);
        return;
    }
    if (hit == UM_HIT_OPEN) {
        row = um_toast_first_openable_row(&w->model, &w->state);
        if (row >= 0) fire(w, UM_ACT_OPEN, row);
        return;
    }
    if (hit == UM_HIT_CLOSE) { fire(w, UM_ACT_CLOSE, -1); return; }
    if (hit == UM_HIT_EXPAND) {
        int target;
        w->state.expanded = !w->state.expanded;
        w->state.scroll_px = 0;
        w->state.focus_row = -1;
        target = um_toast_measure_height(&w->model, &w->state);
        animate_to_height(w, target);
        InvalidateRect(w->hwnd, NULL, FALSE);
        fire(w, UM_ACT_TOGGLE_EXPAND, -1);
        return;
    }
    if (hit >= UM_HIT_ROW && hit < UM_HIT_ROW + UM_UI_MAX_ROWS) {
        /* 无盘符 / 非存储设备（智能笔、网卡、拓展坞、空槽、未解锁卷）
         * 没有"打开"语义：点了不能假装成功，也不该弹错 */
        row = (int)hit - UM_HIT_ROW;
        if (row < w->model.n_rows && w->model.rows[row].openable)
            fire(w, UM_ACT_OPEN_ROW, row);
    } else if (hit >= UM_HIT_ROW_OPEN &&
               hit < UM_HIT_ROW_OPEN + UM_UI_MAX_ROWS) {
        row = (int)hit - UM_HIT_ROW_OPEN;
        if (row < w->model.n_rows && w->model.rows[row].openable)
            fire(w, UM_ACT_OPEN_ROW, row);
    }
}

static void on_click(struct um_toast_win *w, int x, int y)
{
    panel_press(w, x, y);
}

/* 长按：对命中行弹右键菜单（Windows 面板长按菜单）。 */
static void um_toast_hit_press(struct um_toast_win *w, int x, int y)
{
    um_ui_hit hit = um_toast_hit_test(&w->model, &w->state,
                                      w->width, w->height, x, y);
    int row = -1;
    if (hit >= UM_HIT_ROW && hit < UM_HIT_ROW + UM_UI_MAX_ROWS)
        row = (int)hit - UM_HIT_ROW;
    else if (hit >= UM_HIT_ROW_OPEN && hit < UM_HIT_ROW_OPEN + UM_UI_MAX_ROWS)
        row = (int)hit - UM_HIT_ROW_OPEN;
    if (row >= 0 && row < w->model.n_rows)
        show_row_menu(w, row, x, y);
}

/* ---------------------------------------------------------- 窗口过程 ------ */

/* 键盘导航按“可见序号”走，隐藏的非存储行不能被 Tab/方向键选中。 */
static int visible_pos_of(const struct um_toast_win *w, int row)
{
    int i, total = um_toast_visible_count(&w->model, &w->state);
    for (i = 0; i < total; i++)
        if (um_toast_visible_row(&w->model, &w->state, i) == row) return i;
    return -1;
}

static int visible_row_at(const struct um_toast_win *w, int pos)
{
    int total = um_toast_visible_count(&w->model, &w->state);
    if (total <= 0) return -1;
    if (pos < 0) pos = 0;
    if (pos >= total) pos = total - 1;
    return um_toast_visible_row(&w->model, &w->state, pos);
}

static void focus_row(struct um_toast_win *w, int row)
{
    int visible, first, pos;
    w->state.focus_row = row;
    w->state.focus_btn = 0;
    pos = visible_pos_of(w, row);
    if (!w->state.expanded && pos > 0) {
        w->state.expanded = 1;
        animate_to_height(w, um_toast_measure_height(&w->model, &w->state));
        fire(w, UM_ACT_TOGGLE_EXPAND, -1);
    }
    visible = um_toast_rows_visible(&w->model, &w->state, w->height);
    first = w->state.scroll_px / UM_UI_ROW_H;
    if (pos < first) w->state.scroll_px = pos * UM_UI_ROW_H;
    else if (pos >= first + visible)
        w->state.scroll_px = (pos - visible + 1) * UM_UI_ROW_H;
}

static void focus_next(struct um_toast_win *w)
{
    int total = um_toast_visible_count(&w->model, &w->state);
    int pos = visible_pos_of(w, w->state.focus_row);
    /* 折叠态一次只显示一行，Tab 走完这一行就该到按钮区；展开态才逐行走。 */
    int visible = w->state.expanded ? total
                                    : um_toast_rows_visible(&w->model, &w->state, w->height);
    if (w->state.focus_btn == UM_HIT_CLOSE && !w->state.expanded) {
        if (um_toast_first_openable_row(&w->model, &w->state) >= 0) {
            w->state.focus_btn = UM_HIT_OPEN;
            return;
        }
    }
    if (w->state.focus_btn == UM_HIT_CLOSE || w->state.focus_btn == UM_HIT_OPEN ||
        (w->state.focus_row < 0 && !w->state.focus_btn)) {
        if (total) focus_row(w, visible_row_at(w, 0));
        else w->state.focus_btn = UM_HIT_CLOSE;
    } else if (w->state.focus_btn == UM_HIT_EXPAND) {
        w->state.focus_btn = UM_HIT_CLOSE;
    } else if (pos >= 0 && pos + 1 < visible) {
        focus_row(w, visible_row_at(w, pos + 1));
    } else {
        w->state.focus_row = -1;
        w->state.focus_btn = total > 1 ? UM_HIT_EXPAND : UM_HIT_CLOSE;
    }
}

static LRESULT CALLBACK toast_proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    struct um_toast_win *w =
        (struct um_toast_win *)GetWindowLongPtrW(hw, GWLP_USERDATA);

    /* CreateWindowEx 同步跑完整套创建消息，而 userdata 是它返回之后
     * um_toast_win_new 才写进去的 —— 所以创建期消息到达时 w 必然为 NULL。
     * 这里不能对空 w 一律 return 0：WM_NCCREATE 返回 FALSE 就等于否决创建，
     * CreateWindowEx 随即返回 NULL（GetLastError 还是 0，看起来像"没错误地
     * 失败"）；而且 WM_NCCREATE 等创建期消息必须交给 DefWindowProc，否则
     * CREATESTRUCT 里的窗口标题不会被记录，类+标题查找会全部落空。
     * 销毁后 userdata 已在 WM_DESTROY 清空，此处的 w 恒为 NULL，交给
     * DefWindowProc 不会碰到已 free 的对象（也就堵住了旧版 UAF）。 */
    if (!w)
        return DefWindowProcW(hw, msg, wp, lp);

    switch (msg) {
    case WM_CREATE:
        return 0;

    case WM_ERASEBKGND:
        return 1;                       /* 双缓冲：不需要擦除背景 */

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hw, &ps);
        paint_toast(w, hdc);
        EndPaint(hw, &ps);
        return 0;
    }

    case WM_TIMER: {
        if (wp == UM_TIMER_TICK) {
            if (um_toast_tick(&w->state, UM_TICK_MS)) {
                um_toast_win_hide(w);
                fire(w, UM_ACT_AUTOHIDE, -1);
            } else {
                /* 底部 3px 剩余时间条要连续走动；扫描指示也要转。
                 * 10fps 重建一次 drawlist（约 80KB）只在面板可见的 10 秒内发生。 */
                if (w->model.scanning)
                    w->state.spinner_phase = (w->state.spinner_phase + 1) & 7;
                /* 常驻手动面板（ttl 0）且非扫描：没有需要逐帧变化的像素，
                 * 跳过重绘——10fps 全量重建纯耗电（2.6.7）。 */
                if (w->model.scanning || w->state.ttl_ms > 0)
                    InvalidateRect(hw, NULL, FALSE);
            }
        } else if (wp == UM_TIMER_FADE) {
            w->alpha += UM_FADE_STEP;
            if (w->alpha >= 255) {
                w->alpha = 255;
                KillTimer(hw, UM_TIMER_FADE);
            }
            SetLayeredWindowAttributes(hw, 0, (BYTE)w->alpha, LWA_ALPHA);
        } else if (wp == UM_TIMER_LONGPRESS) {
            KillTimer(hw, UM_TIMER_LONGPRESS);
            if (w->touch_active && !w->touch_long_fired &&
                !w->touch_moved && w->touch_scrolling == 0) {
                w->touch_long_fired = 1;
                um_toast_hit_press(w, w->touch_x, w->touch_y);
            }
        } else if (wp == UM_TIMER_ANIM) {
            int elapsed = (int)GetTickCount() - w->anim_start;
            /* t 是 0..100 的百分比（不是毫秒）：ease-out 公式按百分比算。 */
            int t = elapsed * 100 / UM_ANIM_MS;
            if (elapsed < 0) t = 0;
            if (t >= 100) {
                w->animating = 0;
                KillTimer(hw, UM_TIMER_ANIM);
                apply_geometry_at(w, w->anim_to);
                InvalidateRect(hw, NULL, FALSE);
            } else {
                /* ease-out quadratic：1-(1-t)^2 = t*(200-t)/10000 */
                int e = t * (200 - t);
                int h = w->anim_from + (w->anim_to - w->anim_from) * e / 10000;
                apply_geometry_at(w, h);
                InvalidateRect(hw, NULL, FALSE);
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        int x = (int)(short)LOWORD(lp), y = (int)(short)HIWORD(lp);
        um_ui_hit hit;
        int row = -1;
        if (suppress_synth_mouse(w)) return 0;
        if (!w->tracking) {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof tme;
            /* TME_LEAVE|TME_HOVER 都要注：只注 LEAVE 时真 Win32 根本不会发
             * WM_MOUSEHOVER（原实现漏了 TME_HOVER，hover 暂停在生产上是死
             * 功能；现在 WM_MOUSEMOVE 里也直接暂停，双保险）。 */
            tme.dwFlags = TME_LEAVE | TME_HOVER;
            tme.hwndTrack = hw;
            tme.dwHoverTime = HOVER_DEFAULT;
            if (TrackMouseEvent(&tme)) w->tracking = 1;
        }
        um_toast_pause(&w->state);   /* 鼠标在窗内即暂停（1.1.1 enterEvent） */
        hit = um_toast_hit_test(&w->model, &w->state, w->width, w->height,
                                to_logical(w, x), to_logical(w, y));
        if (hit >= UM_HIT_ROW && hit < UM_HIT_ROW + UM_UI_MAX_ROWS)
            row = (int)hit - UM_HIT_ROW;
        if (row != w->state.hover_row || (int)hit != w->state.hover_btn) {
            w->state.hover_row = row;
            w->state.hover_btn = (int)hit;
            InvalidateRect(hw, NULL, FALSE);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        w->tracking = 0;
        w->state.hover_row = -1;
        w->state.hover_btn = 0;
        um_toast_resume(&w->state);      /* 离开后继续倒计时 */
        InvalidateRect(hw, NULL, FALSE);
        return 0;

    case WM_MOUSEHOVER:
        um_toast_pause(&w->state);       /* 悬停暂停（1.1.1 enterEvent） */
        return 0;

    case WM_MOUSEWHEEL: {
        /* 展开态行区滚动（1.1.1 QScroller 的替代：行多时展开区裁不下，
         * 没有滚轮时第 5 行以后永不可见不可点）。折叠态不滚。 */
        int delta = (int)(short)HIWORD(wp);
        int maxs;
        if (!w || !w->state.expanded) return 0;
        maxs = um_toast_max_scroll(&w->model, &w->state, w->height);
        w->state.scroll_px -= (delta / 120) * UM_UI_ROW_H;
        if (w->state.scroll_px < 0) w->state.scroll_px = 0;
        if (w->state.scroll_px > maxs) w->state.scroll_px = maxs;
        InvalidateRect(hw, NULL, FALSE);
        return 0;
    }

    case WM_TOUCH: {
        /* 轻点=点击；展开态上下拖动=滚动；长按=行菜单。只跟踪第一根手指。 */
        UINT count = (UINT)wp, i;
        TOUCHINPUT ti[4];
        if (count > 4) count = 4;
        if (!count || !GetTouchInputInfo((HANDLE)lp, count, ti, sizeof ti[0])) {
            CloseTouchInputHandle((HANDLE)lp);
            return 0;
        }
        for (i = 0; i < count; i++) {
            int x, y;
            POINT pt;
            /* TOUCHINPUT.x/y 是屏幕物理像素 x100（MSDN）：先转客户区坐标，
             * 再进命中测试。面板锚在屏幕右下角，窗口原点不在 (0,0)，直接把
             * 屏幕坐标当客户区坐标用会让 um_toast_hit_test 恒为 UM_HIT_NONE
             * ——触摸下所有按钮都点不动（鼠标消息的 lp 本来就是客户区坐标，
             * 所以鼠标一直正常，只有触摸坏）。 */
            pt.x = ti[i].x / 100;
            pt.y = ti[i].y / 100;
            ScreenToClient(hw, &pt);
            x = to_logical(w, pt.x);
            y = to_logical(w, pt.y);
            if (ti[i].dwFlags & TOUCHEVENTF_DOWN) {
                if (w->touch_active) continue;      /* 第二根手指忽略 */
                w->touch_active = 1;
                w->touch_ever_seen = 1;
                w->touch_id = ti[i].dwID;
                w->touch_x = x;
                w->touch_y = y;
                w->touch_last_y = y;
                w->touch_moved = 0;
                w->touch_long_fired = 0;
                w->touch_scrolling = w->state.expanded &&
                                     y >= UM_UI_ROW_TOP &&
                                     y < w->height - UM_UI_PAD - UM_UI_BTN_H;
                um_toast_pause(&w->state);
                SetTimer(hw, UM_TIMER_LONGPRESS, UM_LONGPRESS_MS, NULL);
            } else if (ti[i].dwFlags & TOUCHEVENTF_MOVE) {
                int dy;
                int maxs;
                if (!w->touch_active || ti[i].dwID != w->touch_id) continue;
                dy = y - w->touch_last_y;
                if (w->touch_scrolling && dy) {
                    maxs = um_toast_max_scroll(&w->model, &w->state, w->height);
                    w->state.scroll_px -= dy;
                    if (w->state.scroll_px < 0) w->state.scroll_px = 0;
                    if (w->state.scroll_px > maxs) w->state.scroll_px = maxs;
                    InvalidateRect(hw, NULL, FALSE);
                }
                w->touch_last_y = y;
                if (abs(x - w->touch_x) > UM_TOUCH_SLOP_PX ||
                    abs(y - w->touch_y) > UM_TOUCH_SLOP_PX) {
                    w->touch_moved = 1;
                    KillTimer(hw, UM_TIMER_LONGPRESS);
                }
            } else if (ti[i].dwFlags & TOUCHEVENTF_CANCEL) {
                /* 手掌/系统取消（TWF_WANTPALM 下真实存在）：绝不触发动作，
                 * 但必须完整复位会话——否则 touch_active 卡死为 1，后续所有
                 * 触摸 DOWN 都被当“第二根手指”丢弃，面板直到隐藏前触摸全灭。 */
                if (!w->touch_active || ti[i].dwID != w->touch_id) continue;
                w->touch_active = 0;
                w->touch_up_tick = GetTickCount();
                KillTimer(hw, UM_TIMER_LONGPRESS);
                w->state.hover_row = -1;
                w->state.hover_btn = 0;
                InvalidateRect(hw, NULL, FALSE);
                w->touch_long_fired = 0;
                w->touch_moved = 0;
                w->touch_scrolling = 0;
                um_toast_resume(&w->state);
            } else if (ti[i].dwFlags & TOUCHEVENTF_UP) {
                if (!w->touch_active || ti[i].dwID != w->touch_id) continue;
                w->touch_active = 0;
                w->touch_up_tick = GetTickCount();
                KillTimer(hw, UM_TIMER_LONGPRESS);
                /* 触摸没有悬停态：抬手清掉遗留的高亮/悬停行，防止上一个
                 * 鼠标会话的“幽灵 hover”挂在视觉状态上（真鼠标的下一次
                 * 移动会自然恢复）。 */
                w->state.hover_row = -1;
                w->state.hover_btn = 0;
                InvalidateRect(hw, NULL, FALSE);
                if (!w->touch_long_fired && !w->touch_moved)
                    panel_press(w, w->touch_x, w->touch_y);
                w->touch_long_fired = 0;
                w->touch_moved = 0;
                w->touch_scrolling = 0;
                um_toast_resume(&w->state);
            }
        }
        CloseTouchInputHandle((HANDLE)lp);
        return 0;
    }

    case WM_LBUTTONUP:
        if (suppress_synth_mouse(w)) return 0;
        on_click(w, to_logical(w, (int)(short)LOWORD(lp)),
                 to_logical(w, (int)(short)HIWORD(lp)));
        return 0;

    case WM_RBUTTONUP: {
        int x = to_logical(w, (int)(short)LOWORD(lp));
        int y = to_logical(w, (int)(short)HIWORD(lp));
        um_ui_hit hit;
        if (suppress_synth_mouse(w)) return 0;
        hit = um_toast_hit_test(&w->model, &w->state, w->width, w->height,
                                x, y);
        if (hit >= UM_HIT_ROW && hit < UM_HIT_ROW + UM_UI_MAX_ROWS)
            show_row_menu(w, (int)hit - UM_HIT_ROW, x, y);
        else if (hit >= UM_HIT_ROW_OPEN && hit < UM_HIT_ROW_OPEN + UM_UI_MAX_ROWS)
            show_row_menu(w, (int)hit - UM_HIT_ROW_OPEN, x, y);
        else if (!w->model.n_rows && !w->model.overview)
            fire(w, UM_ACT_CLOSE, -1);
        return 0;
    }

    case WM_CLOSE:
        fire(w, UM_ACT_CLOSE, -1);
        return 0;

    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) { fire(w, UM_ACT_CLOSE, -1); return 0; }
        if (wp == VK_RETURN) {
            int row = w->state.focus_row;
            if (w->state.focus_btn == UM_HIT_CLOSE) {
                fire(w, UM_ACT_CLOSE, -1);
            } else if (w->state.focus_btn == UM_HIT_EXPAND) {
                um_toast_win_toggle_expand(w);
                fire(w, UM_ACT_TOGGLE_EXPAND, -1);
            } else if (row >= 0 && row < w->model.n_rows) {
                if (w->model.rows[row].openable) fire(w, UM_ACT_OPEN_ROW, row);
            } else {
                int first = um_toast_first_openable_row(&w->model, &w->state);
                if (first >= 0) fire(w, UM_ACT_OPEN, first);
            }
            return 0;
        }
        if (wp == VK_TAB && (w->model.n_rows || w->model.overview)) {
            focus_next(w);
            InvalidateRect(hw, NULL, FALSE);
            return 0;
        }
        if ((wp == VK_UP || wp == VK_DOWN) &&
            um_toast_visible_count(&w->model, &w->state) > 0) {
            int pos = visible_pos_of(w, w->state.focus_row);
            int row;
            if (pos < 0) pos = (wp == VK_DOWN) ? -1 : 0;
            pos += (wp == VK_DOWN) ? 1 : -1;
            row = visible_row_at(w, pos);
            if (row >= 0) focus_row(w, row);
            InvalidateRect(hw, NULL, FALSE);
            return 0;
        }
        break;

    case WM_DESTROY:
        SetWindowLongPtrW(hw, GWLP_USERDATA, 0);
        if (w) {
            KillTimer(hw, UM_TIMER_TICK);
            KillTimer(hw, UM_TIMER_FADE);
            KillTimer(hw, UM_TIMER_LONGPRESS);
            KillTimer(hw, UM_TIMER_ANIM);
        }
        return 0;

    case WM_DPICHANGED: {
        /* HIWORD(wParam) = new DPI of the monitor we just moved onto.  lParam holds
         * the suggested rect, but apply_geometry() re-anchors bottom-right inside the
         * work area itself, so the suggestion is deliberately ignored.  Guard the
         * (abnormal) 0/low case: a 0 dpi would make ui_scale() collapse the window
         * to 0x0 with no way back. */
        int d = (int)HIWORD(wp);
        w->dpi = (d >= 16) ? d : 96;
        if (lp) {
            const RECT *suggested = (const RECT *)lp;
            POINT middle = { suggested->left + (suggested->right - suggested->left) / 2,
                             suggested->top + (suggested->bottom - suggested->top) / 2 };
            w->monitor = MonitorFromPoint(middle, MONITOR_DEFAULTTONEAREST);
        }
        apply_geometry(w);
        InvalidateRect(hw, NULL, FALSE);
        return 0;
    }

    case WM_GETMINMAXINFO: {
        /* WS_POPUP + WS_EX_LAYERED, self-resizing for expand/fit/DPI: pin the
         * track sizes so DefWindowProc's style-derived limits can never clamp a
         * legitimate resize. */
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = 0;
        mm->ptMinTrackSize.y = 0;
        mm->ptMaxTrackSize.x = 0x7fff;
        mm->ptMaxTrackSize.y = 0x7fff;
        return 0;
    }
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

/* --------------------------------------------------------------- 公开 API -- */

int um_toast_win_enable_dpi_awareness(void)
{
#ifndef UM_WIN32_SHIM
    /* PerMonitorV2 first (Win10 1703+): once the process is DPI-aware,
     * GetDeviceCaps(LOGPIXELSY) stops being virtualized to 96 and reports the
     * real DPI.  WM_DPICHANGED then arrives when the window is dragged across
     * monitors (or the scale changes) and re-lays it out for that monitor.
     *
     * These three entry points are resolved dynamically so the binary still
     * starts on Win7/8 (where the first two do not exist).  A union is used
     * instead of a cast so -Wcast-function-type stays quiet without needing
     * WINVER/_WIN32_WINNT bumps. */
    union proc {
        FARPROC                        raw;
        BOOL   (WINAPI *ctx)(void *);      /* SetProcessDpiAwarenessContext */
        HRESULT (WINAPI *aware)(int);      /* SetProcessDpiAwareness        */
        BOOL   (WINAPI *none)(void);       /* SetProcessDPIAware            */
    };
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    HMODULE shc = LoadLibraryW(L"shcore.dll");
    union proc set_ctx, set_aware, set_dpi;
    int ok = 0;

    set_ctx.raw = u32 ? GetProcAddress(u32,
                        "SetProcessDpiAwarenessContext") : NULL;
    set_aware.raw = shc ? GetProcAddress(shc,
                        "SetProcessDpiAwareness") : NULL;
    set_dpi.raw = u32 ? GetProcAddress(u32,
                        "SetProcessDPIAware") : NULL;

    if (set_ctx.raw) {
        /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4; passing
         * the magic value by hand avoids depending on the SDK constant. */
        LONG_PTR per_monitor_v2 = -4;
        if (set_ctx.ctx((void *)per_monitor_v2)) ok = 1;
    }
    if (!ok && set_aware.raw) {
        /* PROCESS_PER_MONITOR_DPI_AWARE == 2 (Win8.1) */
        if (SUCCEEDED(set_aware.aware(2))) ok = 1;
    }
    if (!ok && set_dpi.raw) {
        /* Vista+: system-DPI only, but better than nothing. */
        if (set_dpi.none()) ok = 1;
    }
    if (shc) FreeLibrary(shc);
    return ok;
#else
    return 1;                       /* shim: LOGPIXELSY / monitor 全部可控 */
#endif
}

int um_toast_win_init(void *hinst)
{
    HINSTANCE h = (HINSTANCE)hinst;
    WNDCLASSW wc;
    /* 必须在创建任何 HWND 之前设置：一旦进程已经有窗口，API 会失败。 */
    um_toast_win_enable_dpi_awareness();
    /* NULL（测试/宿主进程未传）时用本进程模块句柄：真 Win32 上
     * RegisterClassW(hInstance=NULL) 会失败，而 GetModuleHandleW(NULL)
     * 恰好就是可执行文件的实例句柄。 */
    if (!h) h = (HINSTANCE)GetModuleHandleW(NULL);
    if (!h) return 0;
    g_hinst = h;
    memset(&wc, 0, sizeof wc);
#ifndef UM_WIN32_SHIM
    wc.lpfnWndProc = toast_proc;
#else
    wc.lpfnWndProc = (LONG_PTR)toast_proc;   /* shim 用 LONG_PTR 存函数指针 */
#endif
    wc.hInstance = h;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = g_class;
    return RegisterClassW(&wc) ? 1 : 0;
}

/* 系统是否深色：HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\
 * Personalize\AppsUseLightTheme == 0 表示深色。读不到就按浅色处理。 */
static int system_dark(void)
{
#ifndef UM_WIN32_SHIM
    HKEY k;
    DWORD v = 1, sz = sizeof v;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS)
        return 0;
    if (RegQueryValueExW(k, L"AppsUseLightTheme", NULL, NULL,
                         (LPBYTE)&v, &sz) != ERROR_SUCCESS)
        v = 1;
    RegCloseKey(k);
    return v == 0;
#else
    return 1;
#endif
}

void um_toast_system_theme(um_theme *theme)
{
    um_theme_resolve(theme, "auto", system_dark());
#ifndef UM_WIN32_SHIM
    HIGHCONTRASTW hc = {0};
    hc.cbSize = sizeof hc;
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) &&
        (hc.dwFlags & HCF_HIGHCONTRASTON)) {
        theme->panel = cref(GetSysColor(COLOR_WINDOW));
        theme->panel2 = theme->panel;
        theme->text = cref(GetSysColor(COLOR_WINDOWTEXT));
        theme->muted = theme->border = theme->progress = theme->text;
        theme->accent = theme->accent_hover = cref(GetSysColor(COLOR_HIGHLIGHT));
        theme->on_accent = cref(GetSysColor(COLOR_HIGHLIGHTTEXT));
        theme->ok = theme->warn = theme->error = theme->text;
    }
#endif
}

um_toast_win *um_toast_win_new(const um_toast_model *m, const um_theme *t,
                               int topmost, int width, int ttl_ms,
                               um_toast_cb cb, void *user)
{
    struct um_toast_win *w = (struct um_toast_win *)calloc(1, sizeof *w);
    DWORD ex;
    HDC   hdc;
    int   pw, ph;

    if (!w) return NULL;
    w->model = *m;
    w->theme = *t;
    w->topmost = topmost;
    w->cb = cb;
    w->user = user;
    w->fit = 1.0;                       /* calloc 给的是 0，必须显式初始化 */
    /* 2.6.3: ttl 原样传入；<=0 = 不自动隐藏（手动面板），不再夹成 10s。 */
    um_toast_state_init(&w->state, ttl_ms);
    w->width  = (width > 0) ? width : UM_UI_WIDTH;
    w->height = um_toast_measure_height(&w->model, &w->state);

    hdc = GetDC(NULL);
    w->dpi = GetDeviceCaps(hdc, LOGPIXELSY);
    if (w->dpi < 16) w->dpi = 96;      /* 防御；注意 75/96 是合法的低 dpi */
    ReleaseDC(NULL, hdc);

    pw = ui_scale(w, w->width);
    ph = ui_scale(w, w->height);

    ex = WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    if (topmost) ex |= WS_EX_TOPMOST;

    /* 0 行信息框与设备面板同一个窗口类（同一套渲染内核），只靠标题区分：
     * 标题 "usbmon" = 设备面板，"usbmon-toast" = 文字信息框。 */
    w->hwnd = CreateWindowExW(ex, g_class,
                              (m->n_rows || m->overview) ? L"usbmon" : L"usbmon-toast",
                              WS_POPUP,
                              0, 0, pw, ph, NULL, NULL,
                              g_hinst, NULL);
    if (!w->hwnd) { free(w); return NULL; }

#ifndef UM_WIN32_SHIM
    /* Win7+：注册触摸输入（TWF_WANTPALM = 手掌不产生触摸）。失败不影响鼠标。 */
    RegisterTouchWindow(w->hwnd, TWF_WANTPALM);
#endif

    SetWindowLongPtrW(w->hwnd, GWLP_USERDATA, (LONG_PTR)w);
    return w;
}

/* 按文本实测推导信息框宽度：三行按各自字号实测后取最大需求，
 * headline 16px / subtitle 12px / summary 13px（96dpi 基准，与 fit 无关），
 * 夹在 [300, UM_UI_WIDTH]。headline/subtitle 的文本盒是 W-2*PAD-60，
 * 所以需求是 w+92；再加 20px 裕量得 w+112；summary 全宽 W-2*PAD，
 * 需求 w+32，加 8px 裕量得 w+40。溢出防护统一交给 apply_geometry 的
 * fit 钳制，这里只管"别太宽"。 */
int um_toast_suggest_width(const um_toast_model *m)
{
    const char *lines[3];
    const int   px[3] = { UM_FONT_PX[UM_F_TITLE], UM_FONT_PX[UM_F_SMALL],
                          UM_FONT_PX[UM_F_BODY] };
    uint16_t    buf[UM_UI_MAX_TEXT];
    HDC  dc;
    SIZE sz;
    int  widths[3] = { 0, 0, 0 };
    int  w, i;

    if (!m) return UM_UI_WIDTH;
    lines[0] = m->headline;
    lines[1] = m->subtitle;
    lines[2] = m->summary;
    dc = GetDC(NULL);
    if (!dc) return 300;
    for (i = 0; i < 3; i++) {
        HFONT f, old;
        int n;
        if (!lines[i] || !lines[i][0]) continue;
        f = make_font(px[i], 96, (i == 0), font_face());
        old = (HFONT)SelectObject(dc, f);
        n = um_ui_utf8_to_utf16(lines[i], buf, UM_UI_MAX_TEXT - 1);
        if (n < 0) n = 0;
        if (n >= UM_UI_MAX_TEXT) n = UM_UI_MAX_TEXT - 1;
        buf[n] = 0;
        if (GetTextExtentPoint32W(dc, buf, n, &sz))
            widths[i] = (int)sz.cx;
        SelectObject(dc, old);
        DeleteObject(f);
    }
    ReleaseDC(NULL, dc);

    w = widths[2] + 2 * UM_UI_PAD + 8;        /* summary：内边距 + 左色条 */
    if (widths[0] + 112 > w) w = widths[0] + 112;   /* headline：盒宽 + 裕量 */
    if (widths[1] + 112 > w) w = widths[1] + 112;   /* subtitle：同上 */
    if (w < 300) w = 300;
    if (w > UM_UI_WIDTH) w = UM_UI_WIDTH;
    return w;
}

/* 槽位偏移：先留出 base_px（设备像素，面板可见时=面板高度），再按槽叠放
 * （每个槽 = 通知高度 + 12 设计空间 px，都按 fit 缩放）。base_px<=0 且
 * slot<=0 时不移动（保持旧 move_slot(0) 的 no-op 语义）。用 SWP_NOSIZE：
 * 槽位变化不改窗口尺寸。 */
void um_toast_win_move_slot_ex(um_toast_win *w, int slot, int base_px)
{
    if (!w || !w->hwnd) return;
    w->slot = slot > 0 ? slot : 0;
    w->above_px = base_px > 0 ? base_px : 0;
    apply_geometry(w);
}

void um_toast_win_move_slot(um_toast_win *w, int slot)
{
    if (slot > 0) um_toast_win_move_slot_ex(w, slot, 0);
}

/* 窗口当前物理高度（设备像素）。面板可见时宿主用它作为通知叠放的基线，
 * 这样 230px 的面板不会被 148px 的通知盖住。 */
int um_toast_win_pixel_height(const um_toast_win *w)
{
    RECT r;
    if (!w || !w->hwnd || !GetWindowRect(w->hwnd, &r)) return 0;
    return (int)(r.bottom - r.top);
}

void um_toast_win_update(um_toast_win *w, const um_toast_model *m)
{
    if (!w || !m) return;
    if (w->state.focus_row >= 0) {
        int focus = w->state.focus_row;
        if (focus >= m->n_rows ||
            strcmp(w->model.rows[focus].instance_id, m->rows[focus].instance_id))
            w->state.focus_row = -1;
    }
    w->model = *m;
    if (w->state.focus_row >= 0 && visible_pos_of(w, w->state.focus_row) < 0)
        w->state.focus_row = -1;
    if (um_toast_visible_count(&w->model, &w->state) <= 1)
        w->state.expanded = 0;
    apply_geometry(w);      /* 尺寸变化时同步窗口与锚点，再重画 */
    InvalidateRect(w->hwnd, NULL, FALSE);
}

void um_toast_win_show(um_toast_win *w)
{
    int was_visible;
    if (!w) return;
    was_visible = w->state.visible;
    if (!was_visible) {
        w->monitor = current_monitor();
        um_toast_state_init(&w->state, w->state.ttl_ms);
    } else {
        w->state.remaining_ms = w->state.ttl_ms;
    }
    w->state.visible = 1;
    /* 只有首次显示才淡入：已可见的面板被事件刷新（um_toast_win_update 后
     * 宿主仍调 show）时重置 alpha=0 会整窗闪一下——先全透明再 130ms 淡回，
     * 打破原地刷新语义。 */
    if (!was_visible) {
        w->alpha = 0;
        SetLayeredWindowAttributes(w->hwnd, 0, 0, LWA_ALPHA);
        SetTimer(w->hwnd, UM_TIMER_FADE, 16, NULL);
    }
    apply_geometry(w);      /* 每次展示都重锚右下角（多屏/分辨率可能变了） */
    SetWindowPos(w->hwnd, w->topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    ShowWindow(w->hwnd, SW_SHOWNOACTIVATE);
    SetTimer(w->hwnd, UM_TIMER_TICK, UM_TICK_MS, NULL);
}

void um_toast_win_hide(um_toast_win *w)
{
    if (!w) return;
    w->state.visible = 0;
    KillTimer(w->hwnd, UM_TIMER_TICK);
    KillTimer(w->hwnd, UM_TIMER_FADE);
    KillTimer(w->hwnd, UM_TIMER_LONGPRESS);
    KillTimer(w->hwnd, UM_TIMER_ANIM);
    w->touch_active = 0;
    ShowWindow(w->hwnd, SW_HIDE);
}

void um_toast_win_set_theme(um_toast_win *w, const um_theme *t)
{
    if (!w) return;
    w->theme = *t;
    InvalidateRect(w->hwnd, NULL, FALSE);
}

void um_toast_win_destroy(um_toast_win *w)
{
    int i;
    if (!w) return;
    /* DestroyWindow 同步跑 WM_DESTROY（清 GWLP_USERDATA + KillTimer）后才返回。
     * 万一它失败（跨线程/已被系统销毁），也要手动清掉 userdata，绝不能让存活
     * 的 HWND 指向马上被 free 的 w。 */
    if (w->hwnd && !DestroyWindow(w->hwnd))
        SetWindowLongPtrW(w->hwnd, GWLP_USERDATA, 0);
    for (i = 0; i < 5; i++) if (w->fonts[i]) DeleteObject(w->fonts[i]);
    free(w);
}

/* ------------------------------------------------------- 外部可查询状态 -- */

int um_toast_win_is_visible(const um_toast_win *w)
{
    return (w && w->state.visible) ? 1 : 0;
}

int um_toast_win_height(const um_toast_win *w)
{
    return w ? w->height : 0;
}

int um_toast_win_is_expanded(const um_toast_win *w)
{
    return (w && w->state.expanded) ? 1 : 0;
}

void um_toast_win_set_ttl(um_toast_win *w, int ttl_ms)
{
    if (!w) return;
    /* ttl <= 0 = 不自动隐藏（手动打开的面板常驻）。 */
    w->state.ttl_ms = ttl_ms > 0 ? ttl_ms : 0;
    w->state.remaining_ms = w->state.ttl_ms;
    w->state.paused = 0;
    InvalidateRect(w->hwnd, NULL, FALSE);
}

void um_toast_win_toggle_expand(um_toast_win *w)
{
    int target;
    if (!w) return;
    w->state.expanded = !w->state.expanded;
    w->state.scroll_px = 0;
    target = um_toast_measure_height(&w->model, &w->state);
    animate_to_height(w, target);
    InvalidateRect(w->hwnd, NULL, FALSE);
}

void um_toast_win_set_scanning(um_toast_win *w, int scanning)
{
    if (!w) return;
    w->model.scanning = scanning ? 1 : 0;
    w->state.spinner_phase = 0;
    InvalidateRect(w->hwnd, NULL, FALSE);
}

void um_toast_win_reanchor(um_toast_win *w)
{
    if (!w || !w->hwnd) return;
    apply_geometry(w);
    InvalidateRect(w->hwnd, NULL, FALSE);
}

/* 供宿主/真机冒烟测试直接向窗口投递消息（Esc 键、菜单注入等）。 */
void *um_toast_win_hwnd(const um_toast_win *w)
{
    return w ? (void *)w->hwnd : NULL;
}

const um_toast_state *um_toast_win_state(const um_toast_win *w)
{
    static um_toast_state nil;
    if (!w) { memset(&nil, 0, sizeof nil); nil.hover_row = -1; nil.focus_row = -1; return &nil; }
    return &w->state;
}

const um_toast_model *um_toast_win_model(const um_toast_win *w)
{
    static um_toast_model nil;
    if (!w) { memset(&nil, 0, sizeof nil); return &nil; }
    return &w->model;
}
