#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern void tf_request_stop(void);
extern int32_t tf_autostart_is_enabled(void);
extern int32_t tf_autostart_set(int32_t enable);

/* Per-pixel alpha Wispr-Flow-style floating pill HUD + Windows System Tray icon
 * using pure Win32 GDI + UpdateLayeredWindow + Shell_NotifyIconW (zero UWP/GDI+).
 * Never steals keyboard focus (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT).
 */

#define HUD_CANVAS_W 360
#define HUD_CANVAS_H 64
#define HUD_TIMER_ID 1
#define HUD_FRAME_MS 33
#define HUD_DONE_HOLD_MS 1350
#define HUD_FADE_MS 220

#define WM_TRAYICON (WM_APP + 1)
#define TRAY_ICON_ID 1
#define HUD_MAX_LANGS 16

enum {
    IDM_TITLE = 100,
    IDM_HK_RALT = 101,
    IDM_HK_RCTRL = 102,
    IDM_HK_F9 = 103,
    IDM_HK_CTRL_SPACE = 104,
    IDM_PASTE_CTRLV = 201,
    IDM_PASTE_SHIFTINS = 202,
    IDM_PASTE_TYPE = 203,
    IDM_LANG_BASE = 300,
    IDM_LANG_RESCAN = 350,
    IDM_EDIT_VOCAB = 400,
    IDM_AUTOSTART = 401,
    IDM_QUIT = 999
};

enum {
    HUD_STATE_HIDDEN = 0,
    HUD_STATE_LISTENING = 1,
    HUD_STATE_TRANSCRIBING = 2,
    HUD_STATE_DONE = 3,
    HUD_STATE_WARN = 4
};

typedef struct {
    CRITICAL_SECTION cs;
    int cs_init;
    HANDLE thread;
    HWND hwnd;
    volatile LONG running;
    volatile LONG ready;

    int state;
    volatile LONG hotkey_mode;
    volatile LONG paste_mode;
    volatile LONG pending_action; /* -1 = none, 0..15 = lang idx, -2 = rescan models, -3 = edit vocab */
    int lang_count;
    int active_lang;
    wchar_t lang_labels[HUD_MAX_LANGS][64];
    float target_level;
    float smooth_level;
    float bar_heights[9];
    uint32_t anim_tick;
    DWORD done_since_ms;
    wchar_t preview[96];

    NOTIFYICONDATAW nid;
    int tray_added;
    HICON tray_icon;

    HDC mem_dc;
    HBITMAP dib;
    HBITMAP old_bmp;
    uint32_t *pixels;
    HFONT font;
} TfHud;

static TfHud g_hud;

static float tf_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Signed distance to an axis-aligned rounded rectangle centered at (cx, cy)
 * with half-extents (hx, hy) and corner radius r. Negative inside, positive outside. */
static float sdf_round_rect(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = fabsf(px - cx) - (hx - r);
    float qy = fabsf(py - cy) - (hy - r);
    float ax = qx > 0.0f ? qx : 0.0f;
    float ay = qy > 0.0f ? qy : 0.0f;
    float outside = sqrtf(ax * ax + ay * ay);
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f) inside = 0.0f;
    return outside + inside - r;
}

/* Alpha-over composite premultiplied BGRA pixel onto canvas. */
static void blend_pixel(uint32_t *dst_px, uint8_t r, uint8_t g, uint8_t b, float a) {
    if (a <= 0.001f) return;
    if (a > 1.0f) a = 1.0f;

    uint32_t d = *dst_px;
    float db = (float)(d & 0xFF);
    float dg = (float)((d >> 8) & 0xFF);
    float dr = (float)((d >> 16) & 0xFF);
    float da = (float)((d >> 24) & 0xFF) / 255.0f;

    float inv = 1.0f - a;
    float out_r = (float)r * a + dr * inv;
    float out_g = (float)g * a + dg * inv;
    float out_b = (float)b * a + db * inv;
    float out_a = a + da * inv;

    uint32_t ir = (uint32_t)tf_clampf(out_r + 0.5f, 0.0f, 255.0f);
    uint32_t ig = (uint32_t)tf_clampf(out_g + 0.5f, 0.0f, 255.0f);
    uint32_t ib = (uint32_t)tf_clampf(out_b + 0.5f, 0.0f, 255.0f);
    uint32_t ia = (uint32_t)tf_clampf(out_a * 255.0f + 0.5f, 0.0f, 255.0f);

    *dst_px = (ia << 24) | (ir << 16) | (ig << 8) | ib;
}

static void draw_circle(uint32_t *px, float cx, float cy, float radius,
                        uint8_t r, uint8_t g, uint8_t b, float alpha) {
    int x0 = (int)floorf(cx - radius - 2.0f);
    int x1 = (int)ceilf(cx + radius + 2.0f);
    int y0 = (int)floorf(cy - radius - 2.0f);
    int y1 = (int)ceilf(cy + radius + 2.0f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= HUD_CANVAS_W) x1 = HUD_CANVAS_W - 1;
    if (y1 >= HUD_CANVAS_H) y1 = HUD_CANVAS_H - 1;

    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x + 0.5f - cx;
            float dy = (float)y + 0.5f - cy;
            float d = sqrtf(dx * dx + dy * dy) - radius;
            float cov = tf_clampf(0.5f - d, 0.0f, 1.0f);
            if (cov > 0.0f) {
                blend_pixel(&px[y * HUD_CANVAS_W + x], r, g, b, cov * alpha);
            }
        }
    }
}

static void draw_capsule(uint32_t *px, float x, float y, float w, float h,
                         uint8_t r, uint8_t g, uint8_t b, float alpha) {
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hx = w * 0.5f;
    float hy = h * 0.5f;
    float rad = hx < hy ? hx : hy;

    int x0 = (int)floorf(x - 1.5f);
    int x1 = (int)ceilf(x + w + 1.5f);
    int y0 = (int)floorf(y - 1.5f);
    int y1 = (int)ceilf(y + h + 1.5f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= HUD_CANVAS_W) x1 = HUD_CANVAS_W - 1;
    if (y1 >= HUD_CANVAS_H) y1 = HUD_CANVAS_H - 1;

    for (int py = y0; py <= y1; py++) {
        for (int px_i = x0; px_i <= x1; px_i++) {
            float d = sdf_round_rect((float)px_i + 0.5f, (float)py + 0.5f, cx, cy, hx, hy, rad);
            float cov = tf_clampf(0.5f - d, 0.0f, 1.0f);
            if (cov > 0.0f) {
                blend_pixel(&px[py * HUD_CANVAS_W + px_i], r, g, b, cov * alpha);
            }
        }
    }
}

/* Draw white GDI text into the layered DIB while fixing GDI's zeroed alpha byte
 * by comparing against a scratch solid-black canvas. */
static void draw_crisp_text(HDC base_dc, uint32_t *dst_pixels, HFONT font,
                            const wchar_t *text, int left, int top, int right, int bottom,
                            uint8_t tr, uint8_t tg, uint8_t tb, float opacity) {
    int w = right - left;
    int h = bottom - top;
    if (w <= 0 || h <= 0 || text == NULL || text[0] == L'\0') {
        return;
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint32_t *tmp_px = NULL;
    HBITMAP tmp_bmp = CreateDIBSection(base_dc, &bmi, DIB_RGB_COLORS, (void **)&tmp_px, NULL, 0);
    if (tmp_bmp == NULL || tmp_px == NULL) {
        if (tmp_bmp) DeleteObject(tmp_bmp);
        return;
    }

    HDC tmp_dc = CreateCompatibleDC(base_dc);
    HBITMAP old_bmp = (HBITMAP)SelectObject(tmp_dc, tmp_bmp);
    HFONT old_font = (HFONT)SelectObject(tmp_dc, font);

    memset(tmp_px, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
    SetBkMode(tmp_dc, TRANSPARENT);
    SetTextColor(tmp_dc, RGB(255, 255, 255));

    RECT rc = { 0, 0, w, h };
    DrawTextW(tmp_dc, text, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    GdiFlush();

    for (int y = 0; y < h; y++) {
        int dy = top + y;
        if (dy < 0 || dy >= HUD_CANVAS_H) continue;
        for (int x = 0; x < w; x++) {
            int dx = left + x;
            if (dx < 0 || dx >= HUD_CANVAS_W) continue;
            uint32_t p = tmp_px[y * w + x];
            /* Take luminance of anti-aliased white text on black as coverage alpha. */
            uint32_t b_c = p & 0xFF;
            uint32_t g_c = (p >> 8) & 0xFF;
            uint32_t r_c = (p >> 16) & 0xFF;
            uint32_t lum = (r_c * 77 + g_c * 150 + b_c * 29) >> 8;
            if (lum > 0) {
                float cov = ((float)lum / 255.0f) * opacity;
                blend_pixel(&dst_pixels[dy * HUD_CANVAS_W + dx], tr, tg, tb, cov);
            }
        }
    }

    SelectObject(tmp_dc, old_font);
    SelectObject(tmp_dc, old_bmp);
    DeleteDC(tmp_dc);
    DeleteObject(tmp_bmp);
}

static void hud_position_window(HWND hwnd) {
    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = 0;
        work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    int x = work.left + ((work.right - work.left) - HUD_CANVAS_W) / 2;
    int y = work.bottom - HUD_CANVAS_H - 18;
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, HUD_CANVAS_W, HUD_CANVAS_H,
                 SWP_NOACTIVATE | SWP_NOSIZE);
}

static void hud_render(void) {
    if (g_hud.hwnd == NULL || g_hud.pixels == NULL) {
        return;
    }

    EnterCriticalSection(&g_hud.cs);
    int state = g_hud.state;
    float target_lvl = g_hud.target_level;
    DWORD done_since = g_hud.done_since_ms;
    wchar_t preview[96];
    memcpy(preview, g_hud.preview, sizeof(preview));
    preview[95] = L'\0';
    LeaveCriticalSection(&g_hud.cs);

    float master_alpha = 1.0f;
    if (state == HUD_STATE_DONE || state == HUD_STATE_WARN) {
        DWORD elapsed = GetTickCount() - done_since;
        if (elapsed >= HUD_DONE_HOLD_MS + HUD_FADE_MS) {
            EnterCriticalSection(&g_hud.cs);
            if (g_hud.state == HUD_STATE_DONE || g_hud.state == HUD_STATE_WARN) {
                g_hud.state = HUD_STATE_HIDDEN;
            }
            LeaveCriticalSection(&g_hud.cs);
            ShowWindow(g_hud.hwnd, SW_HIDE);
            return;
        } else if (elapsed > HUD_DONE_HOLD_MS) {
            master_alpha = 1.0f - (float)(elapsed - HUD_DONE_HOLD_MS) / (float)HUD_FADE_MS;
            master_alpha = tf_clampf(master_alpha, 0.0f, 1.0f);
        }
    }

    if (state == HUD_STATE_HIDDEN) {
        if (IsWindowVisible(g_hud.hwnd)) {
            ShowWindow(g_hud.hwnd, SW_HIDE);
        }
        return;
    }

    g_hud.anim_tick++;
    float t = (float)g_hud.anim_tick * 0.14f;

    /* Smooth audio level for responsive bars. */
    if (target_lvl > g_hud.smooth_level) {
        g_hud.smooth_level = g_hud.smooth_level * 0.35f + target_lvl * 0.65f;
    } else {
        g_hud.smooth_level = g_hud.smooth_level * 0.78f + target_lvl * 0.22f;
    }

    float pill_w = 224.0f;
    if (state == HUD_STATE_TRANSCRIBING) {
        pill_w = 198.0f;
    } else if (state == HUD_STATE_DONE) {
        pill_w = 336.0f;
    } else if (state == HUD_STATE_WARN) {
        pill_w = 264.0f;
    }
    float pill_h = 42.0f;
    float cx = (float)HUD_CANVAS_W * 0.5f;
    float cy = (float)HUD_CANVAS_H * 0.5f - 2.0f;
    float hx = pill_w * 0.5f;
    float hy = pill_h * 0.5f;
    float radius = hy;

    /* Clear canvas to fully transparent. */
    memset(g_hud.pixels, 0, (size_t)HUD_CANVAS_W * (size_t)HUD_CANVAS_H * sizeof(uint32_t));

    /* Draw soft drop shadow + obsidian pill + crisp subtle top/rim highlight. */
    for (int y = 0; y < HUD_CANVAS_H; y++) {
        for (int x = 0; x < HUD_CANVAS_W; x++) {
            float fx = (float)x + 0.5f;
            float fy = (float)y + 0.5f;

            /* Soft shadow shifted 3 px downward. */
            float ds = sdf_round_rect(fx, fy - 3.0f, cx, cy, hx + 1.0f, hy + 1.0f, radius + 1.0f);
            if (ds < 10.0f) {
                float sa = tf_clampf(1.0f - (ds + 2.0f) / 12.0f, 0.0f, 1.0f);
                sa = sa * sa * 0.36f * master_alpha;
                blend_pixel(&g_hud.pixels[y * HUD_CANVAS_W + x], 0, 0, 0, sa);
            }

            /* Pill body. */
            float d = sdf_round_rect(fx, fy, cx, cy, hx, hy, radius);
            float cov = tf_clampf(0.5f - d, 0.0f, 1.0f);
            if (cov > 0.0f) {
                /* Subtle vertical sheen inside obsidian surface. */
                float vgrad = tf_clampf((fy - (cy - hy)) / pill_h, 0.0f, 1.0f);
                uint8_t bg_r = (uint8_t)(26.0f - vgrad * 8.0f);
                uint8_t bg_g = (uint8_t)(26.0f - vgrad * 8.0f);
                uint8_t bg_b = (uint8_t)(32.0f - vgrad * 9.0f);
                blend_pixel(&g_hud.pixels[y * HUD_CANVAS_W + x], bg_r, bg_g, bg_b, cov * 0.94f * master_alpha);

                /* 1 px hairline inner highlight rim. */
                if (d > -1.35f) {
                    float rim_cov = tf_clampf((d + 1.35f) / 1.35f, 0.0f, 1.0f) * cov;
                    if (state == HUD_STATE_LISTENING) {
                        blend_pixel(&g_hud.pixels[y * HUD_CANVAS_W + x], 229, 57, 69, rim_cov * 0.38f * master_alpha);
                    } else if (state == HUD_STATE_DONE) {
                        blend_pixel(&g_hud.pixels[y * HUD_CANVAS_W + x], 52, 211, 153, rim_cov * 0.32f * master_alpha);
                    } else if (state == HUD_STATE_WARN) {
                        blend_pixel(&g_hud.pixels[y * HUD_CANVAS_W + x], 245, 158, 11, rim_cov * 0.42f * master_alpha);
                    } else {
                        blend_pixel(&g_hud.pixels[y * HUD_CANVAS_W + x], 255, 255, 255, rim_cov * 0.14f * master_alpha);
                    }
                }
            }
        }
    }

    float left_edge = cx - hx;

    if (state == HUD_STATE_LISTENING) {
        /* Pulsing crimson status dot + soft halo. */
        float pulse = 0.5f + 0.5f * sinf(t * 2.2f);
        float dot_x = left_edge + 22.0f;
        draw_circle(g_hud.pixels, dot_x, cy, 8.0f + pulse * 2.5f, 229, 57, 69, (0.16f + pulse * 0.10f) * master_alpha);
        draw_circle(g_hud.pixels, dot_x, cy, 4.6f, 239, 68, 80, master_alpha);

        /* 9 animated waveform bars driven by real live mic RMS amplitude. */
        float level = tf_clampf(g_hud.smooth_level * 3.8f, 0.06f, 1.0f);
        float bars_x = left_edge + 42.0f;
        for (int i = 0; i < 9; i++) {
            float center_weight = 1.0f - fabsf((float)i - 4.0f) * 0.15f;
            float wave = 0.55f + 0.45f * sinf(t * 2.8f + (float)i * 0.85f);
            float desired = 5.0f + (18.0f * level * center_weight * wave);
            g_hud.bar_heights[i] = g_hud.bar_heights[i] * 0.45f + desired * 0.55f;
            float bh = tf_clampf(g_hud.bar_heights[i], 4.5f, 24.0f);
            draw_capsule(g_hud.pixels, bars_x + (float)i * 7.5f, cy - bh * 0.5f, 3.6f, bh,
                         239, 83, 94, (0.72f + 0.28f * center_weight) * master_alpha);
        }

        draw_crisp_text(g_hud.mem_dc, g_hud.pixels, g_hud.font, L"Listening",
                        (int)(bars_x + 76.0f), (int)(cy - 12.0f), (int)(cx + hx - 14.0f), (int)(cy + 12.0f),
                        244, 244, 248, 0.95f * master_alpha);
    } else if (state == HUD_STATE_TRANSCRIBING) {
        /* Three traveling crimson-white dots. */
        float start_x = left_edge + 24.0f;
        for (int i = 0; i < 3; i++) {
            float phase = 0.5f + 0.5f * sinf(t * 2.6f - (float)i * 1.05f);
            float dy = -phase * 3.0f;
            draw_circle(g_hud.pixels, start_x + (float)i * 11.0f, cy + dy, 3.2f,
                        229, 80, 92, (0.45f + 0.55f * phase) * master_alpha);
        }
        draw_crisp_text(g_hud.mem_dc, g_hud.pixels, g_hud.font, L"Transcribing...",
                        (int)(start_x + 36.0f), (int)(cy - 12.0f), (int)(cx + hx - 14.0f), (int)(cy + 12.0f),
                        236, 236, 242, 0.94f * master_alpha);
    } else if (state == HUD_STATE_DONE) {
        float dot_x = left_edge + 22.0f;
        draw_circle(g_hud.pixels, dot_x, cy, 7.5f, 52, 211, 153, 0.20f * master_alpha);
        draw_circle(g_hud.pixels, dot_x, cy, 4.4f, 52, 211, 153, master_alpha);

        const wchar_t *label = preview[0] != L'\0' ? preview : L"Pasted";
        draw_crisp_text(g_hud.mem_dc, g_hud.pixels, g_hud.font, label,
                        (int)(left_edge + 38.0f), (int)(cy - 12.0f), (int)(cx + hx - 16.0f), (int)(cy + 12.0f),
                        244, 244, 248, 0.95f * master_alpha);
    } else if (state == HUD_STATE_WARN) {
        float dot_x = left_edge + 22.0f;
        draw_circle(g_hud.pixels, dot_x, cy, 7.5f, 245, 158, 11, 0.22f * master_alpha);
        draw_circle(g_hud.pixels, dot_x, cy, 4.4f, 245, 158, 11, master_alpha);

        const wchar_t *label = preview[0] != L'\0' ? preview : L"No words recognized";
        draw_crisp_text(g_hud.mem_dc, g_hud.pixels, g_hud.font, label,
                        (int)(left_edge + 38.0f), (int)(cy - 12.0f), (int)(cx + hx - 16.0f), (int)(cy + 12.0f),
                        253, 230, 138, 0.96f * master_alpha);
    }

    if (!IsWindowVisible(g_hud.hwnd)) {
        hud_position_window(g_hud.hwnd);
        ShowWindow(g_hud.hwnd, SW_SHOWNOACTIVATE);
    }

    POINT pt_src = { 0, 0 };
    SIZE sz = { HUD_CANVAS_W, HUD_CANVAS_H };
    BLENDFUNCTION bf;
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;

    HDC screen_dc = GetDC(NULL);
    UpdateLayeredWindow(g_hud.hwnd, screen_dc, NULL, &sz, g_hud.mem_dc, &pt_src, 0, &bf, ULW_ALPHA);
    ReleaseDC(NULL, screen_dc);
}

static void hud_show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    HMENU lang_sub = CreatePopupMenu();
    HMENU hk_sub = CreatePopupMenu();
    HMENU paste_sub = CreatePopupMenu();
    if (!menu || !lang_sub || !hk_sub || !paste_sub) {
        if (menu) DestroyMenu(menu);
        if (lang_sub) DestroyMenu(lang_sub);
        if (hk_sub) DestroyMenu(hk_sub);
        if (paste_sub) DestroyMenu(paste_sub);
        return;
    }

    LONG hk = InterlockedCompareExchange(&g_hud.hotkey_mode, 0, 0);
    LONG pm = InterlockedCompareExchange(&g_hud.paste_mode, 0, 0);
    int autostart = tf_autostart_is_enabled();

    EnterCriticalSection(&g_hud.cs);
    int lc = g_hud.lang_count;
    int al = g_hud.active_lang;
    wchar_t labels[HUD_MAX_LANGS][64];
    for (int i = 0; i < lc && i < HUD_MAX_LANGS; i++) {
        memcpy(labels[i], g_hud.lang_labels[i], sizeof(labels[i]));
        labels[i][63] = L'\0';
    }
    LeaveCriticalSection(&g_hud.cs);

    for (int i = 0; i < lc && i < HUD_MAX_LANGS; i++) {
        AppendMenuW(lang_sub, MF_STRING | (i == al ? MF_CHECKED : 0), (UINT_PTR)(IDM_LANG_BASE + i), labels[i]);
    }
    if (lc > 0) {
        AppendMenuW(lang_sub, MF_SEPARATOR, 0, NULL);
    }
    AppendMenuW(lang_sub, MF_STRING, IDM_LANG_RESCAN, L"Rescan models folder");

    AppendMenuW(hk_sub, MF_STRING | (hk == 0 ? MF_CHECKED : 0), IDM_HK_RALT, L"Right Alt");
    AppendMenuW(hk_sub, MF_STRING | (hk == 1 ? MF_CHECKED : 0), IDM_HK_RCTRL, L"Right Ctrl");
    AppendMenuW(hk_sub, MF_STRING | (hk == 2 ? MF_CHECKED : 0), IDM_HK_F9, L"F9");
    AppendMenuW(hk_sub, MF_STRING | (hk == 3 ? MF_CHECKED : 0), IDM_HK_CTRL_SPACE, L"Ctrl + Space");

    AppendMenuW(paste_sub, MF_STRING | (pm == 0 ? MF_CHECKED : 0), IDM_PASTE_CTRLV, L"Ctrl + V (default)");
    AppendMenuW(paste_sub, MF_STRING | (pm == 1 ? MF_CHECKED : 0), IDM_PASTE_SHIFTINS, L"Shift + Insert (Git Bash)");
    AppendMenuW(paste_sub, MF_STRING | (pm == 2 ? MF_CHECKED : 0), IDM_PASTE_TYPE, L"Direct Unicode Typing");

    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, IDM_TITLE, L"tinyflow v0.2.0 (Offline TinyASR)");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)lang_sub, L"Language / Model");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)hk_sub, L"Push-to-Talk Hotkey");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)paste_sub, L"Paste Mode");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_EDIT_VOCAB, L"Edit Custom Vocabulary (vocab.txt)");
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_QUIT, L"Quit tinyflow");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
        pt.x, pt.y, 0, hwnd, NULL
    );
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd >= IDM_LANG_BASE && cmd < (UINT)(IDM_LANG_BASE + HUD_MAX_LANGS)) {
        InterlockedExchange(&g_hud.pending_action, (LONG)(cmd - IDM_LANG_BASE));
        return;
    }

    switch (cmd) {
        case IDM_HK_RALT:
            InterlockedExchange(&g_hud.hotkey_mode, 0);
            break;
        case IDM_HK_RCTRL:
            InterlockedExchange(&g_hud.hotkey_mode, 1);
            break;
        case IDM_HK_F9:
            InterlockedExchange(&g_hud.hotkey_mode, 2);
            break;
        case IDM_HK_CTRL_SPACE:
            InterlockedExchange(&g_hud.hotkey_mode, 3);
            break;
        case IDM_PASTE_CTRLV:
            InterlockedExchange(&g_hud.paste_mode, 0);
            break;
        case IDM_PASTE_SHIFTINS:
            InterlockedExchange(&g_hud.paste_mode, 1);
            break;
        case IDM_PASTE_TYPE:
            InterlockedExchange(&g_hud.paste_mode, 2);
            break;
        case IDM_LANG_RESCAN:
            InterlockedExchange(&g_hud.pending_action, -2);
            break;
        case IDM_EDIT_VOCAB:
            InterlockedExchange(&g_hud.pending_action, -3);
            break;
        case IDM_AUTOSTART: {
            int next_val = autostart ? 0 : 1;
            if (tf_autostart_set(next_val) == 0) {
                const char *msg = next_val ? "Start with Windows: ON" : "Start with Windows: OFF";
                EnterCriticalSection(&g_hud.cs);
                g_hud.state = HUD_STATE_DONE;
                g_hud.done_since_ms = GetTickCount();
                int wn = MultiByteToWideChar(CP_UTF8, 0, msg, -1, g_hud.preview, 95);
                if (wn <= 0) g_hud.preview[0] = L'\0';
                g_hud.preview[95] = L'\0';
                LeaveCriticalSection(&g_hud.cs);
            }
            break;
        }
        case IDM_QUIT:
            tf_request_stop();
            break;
        default:
            break;
    }
}

static LRESULT CALLBACK tf_hud_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_TRAYICON:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU || lp == WM_LBUTTONUP) {
                hud_show_tray_menu(hwnd);
            }
            return 0;
        case WM_TIMER:
            if (wp == HUD_TIMER_ID) {
                hud_render();
            }
            return 0;
        case WM_DESTROY:
            if (g_hud.tray_added) {
                Shell_NotifyIconW(NIM_DELETE, &g_hud.nid);
                g_hud.tray_added = 0;
            }
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static DWORD WINAPI tf_hud_thread_proc(LPVOID param) {
    (void)param;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tf_hud_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"TinyFlowHudPillClass";
    RegisterClassExW(&wc);

    DWORD ex_style = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    HWND hwnd = CreateWindowExW(
        ex_style,
        wc.lpszClassName,
        L"tinyflow",
        WS_POPUP,
        0, 0, HUD_CANVAS_W, HUD_CANVAS_H,
        NULL, NULL, wc.hInstance, NULL
    );
    if (hwnd == NULL) {
        InterlockedExchange(&g_hud.ready, -1);
        return 1;
    }

    HDC screen_dc = GetDC(NULL);
    g_hud.mem_dc = CreateCompatibleDC(screen_dc);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = HUD_CANVAS_W;
    bmi.bmiHeader.biHeight = -HUD_CANVAS_H; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    g_hud.dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, (void **)&g_hud.pixels, NULL, 0);
    ReleaseDC(NULL, screen_dc);

    if (g_hud.dib == NULL || g_hud.pixels == NULL) {
        DestroyWindow(hwnd);
        InterlockedExchange(&g_hud.ready, -1);
        return 1;
    }
    g_hud.old_bmp = (HBITMAP)SelectObject(g_hud.mem_dc, g_hud.dib);

    g_hud.font = CreateFontW(
        -15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
    );

    g_hud.hwnd = hwnd;
    hud_position_window(hwnd);

    /* Register Windows System Tray icon using the EXE's embedded resource icon (ID 1). */
    HICON hico = (HICON)LoadImageW(
        wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR
    );
    if (hico == NULL) {
        hico = LoadIconW(NULL, MAKEINTRESOURCEW(32512));
    } else {
        g_hud.tray_icon = hico;
    }
    memset(&g_hud.nid, 0, sizeof(g_hud.nid));
    g_hud.nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_hud.nid.hWnd = hwnd;
    g_hud.nid.uID = TRAY_ICON_ID;
    g_hud.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_hud.nid.uCallbackMessage = WM_TRAYICON;
    g_hud.nid.hIcon = hico;
    memcpy(g_hud.nid.szTip, L"tinyflow - Offline Voice to Prompt", sizeof(L"tinyflow - Offline Voice to Prompt"));
    if (Shell_NotifyIconW(NIM_ADD, &g_hud.nid)) {
        g_hud.tray_added = 1;
    }

    SetTimer(hwnd, HUD_TIMER_ID, HUD_FRAME_MS, NULL);
    InterlockedExchange(&g_hud.ready, 1);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    KillTimer(hwnd, HUD_TIMER_ID);
    if (g_hud.tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_hud.nid);
        g_hud.tray_added = 0;
    }
    if (g_hud.tray_icon) {
        DestroyIcon(g_hud.tray_icon);
        g_hud.tray_icon = NULL;
    }
    if (g_hud.font) {
        DeleteObject(g_hud.font);
        g_hud.font = NULL;
    }
    if (g_hud.mem_dc) {
        if (g_hud.old_bmp) SelectObject(g_hud.mem_dc, g_hud.old_bmp);
        if (g_hud.dib) DeleteObject(g_hud.dib);
        DeleteDC(g_hud.mem_dc);
        g_hud.mem_dc = NULL;
        g_hud.dib = NULL;
        g_hud.pixels = NULL;
    }
    g_hud.hwnd = NULL;
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

int32_t tf_hud_init(void) {
    if (InterlockedCompareExchange(&g_hud.running, 1, 0) != 0) {
        return 0;
    }
    memset(&g_hud, 0, sizeof(g_hud));
    g_hud.running = 1;
    g_hud.pending_action = -1;
    g_hud.active_lang = -1;
    InitializeCriticalSection(&g_hud.cs);
    g_hud.cs_init = 1;

    g_hud.thread = CreateThread(NULL, 0, tf_hud_thread_proc, NULL, 0, NULL);
    if (g_hud.thread == NULL) {
        DeleteCriticalSection(&g_hud.cs);
        g_hud.cs_init = 0;
        g_hud.running = 0;
        return 1;
    }

    for (int i = 0; i < 100; i++) {
        LONG r = InterlockedCompareExchange(&g_hud.ready, 0, 0);
        if (r != 0) {
            return r > 0 ? 0 : 2;
        }
        Sleep(10);
    }
    return 3;
}

void tf_hud_set_listening(float rms_level) {
    if (!g_hud.cs_init) return;
    EnterCriticalSection(&g_hud.cs);
    g_hud.state = HUD_STATE_LISTENING;
    g_hud.target_level = tf_clampf(rms_level, 0.0f, 1.0f);
    LeaveCriticalSection(&g_hud.cs);
}

void tf_hud_set_transcribing(void) {
    if (!g_hud.cs_init) return;
    EnterCriticalSection(&g_hud.cs);
    g_hud.state = HUD_STATE_TRANSCRIBING;
    g_hud.target_level = 0.0f;
    LeaveCriticalSection(&g_hud.cs);
}

static void tf_hud_set_toast(int target_state, const uint8_t *utf8, size_t utf8_len) {
    if (!g_hud.cs_init) return;
    wchar_t wtmp[96];
    wtmp[0] = L'\0';
    if (utf8 != NULL && utf8_len > 0) {
        int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, wtmp, 95);
        if (n > 0) {
            wtmp[n] = L'\0';
            for (int i = 0; i < n; i++) {
                if (wtmp[i] == L'\r' || wtmp[i] == L'\n') {
                    wtmp[i] = L' ';
                }
            }
        }
    }
    EnterCriticalSection(&g_hud.cs);
    g_hud.state = target_state;
    g_hud.done_since_ms = GetTickCount();
    memcpy(g_hud.preview, wtmp, sizeof(g_hud.preview));
    g_hud.preview[95] = L'\0';
    LeaveCriticalSection(&g_hud.cs);
}

void tf_hud_set_done(const uint8_t *utf8, size_t utf8_len) {
    tf_hud_set_toast(HUD_STATE_DONE, utf8, utf8_len);
}

void tf_hud_set_warn(const uint8_t *utf8, size_t utf8_len) {
    tf_hud_set_toast(HUD_STATE_WARN, utf8, utf8_len);
}

void tf_hud_set_config(int32_t hotkey_mode, int32_t paste_mode) {
    InterlockedExchange(&g_hud.hotkey_mode, (LONG)hotkey_mode);
    InterlockedExchange(&g_hud.paste_mode, (LONG)paste_mode);
}

int32_t tf_hud_get_hotkey(void) {
    return (int32_t)InterlockedCompareExchange(&g_hud.hotkey_mode, 0, 0);
}

int32_t tf_hud_get_paste_mode(void) {
    return (int32_t)InterlockedCompareExchange(&g_hud.paste_mode, 0, 0);
}

void tf_hud_clear_langs(void) {
    if (!g_hud.cs_init) return;
    EnterCriticalSection(&g_hud.cs);
    g_hud.lang_count = 0;
    g_hud.active_lang = -1;
    LeaveCriticalSection(&g_hud.cs);
}

void tf_hud_add_lang(const uint8_t *label_utf8, size_t len, int32_t is_active) {
    if (!g_hud.cs_init || label_utf8 == NULL || len == 0) return;
    EnterCriticalSection(&g_hud.cs);
    if (g_hud.lang_count < HUD_MAX_LANGS) {
        int idx = g_hud.lang_count;
        int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)label_utf8, (int)len, g_hud.lang_labels[idx], 63);
        if (wn > 0) {
            g_hud.lang_labels[idx][wn] = L'\0';
            if (is_active) {
                g_hud.active_lang = idx;
            }
            g_hud.lang_count++;
        }
    }
    LeaveCriticalSection(&g_hud.cs);
}

int32_t tf_hud_take_action(void) {
    return (int32_t)InterlockedExchange(&g_hud.pending_action, -1);
}

void tf_hud_hide(void) {
    if (!g_hud.cs_init) return;
    EnterCriticalSection(&g_hud.cs);
    g_hud.state = HUD_STATE_HIDDEN;
    g_hud.target_level = 0.0f;
    LeaveCriticalSection(&g_hud.cs);
}

void tf_hud_shutdown(void) {
    if (InterlockedCompareExchange(&g_hud.running, 0, 1) != 1) {
        return;
    }
    if (g_hud.hwnd != NULL) {
        PostMessageW(g_hud.hwnd, WM_CLOSE, 0, 0);
    }
    if (g_hud.thread != NULL) {
        WaitForSingleObject(g_hud.thread, 1500);
        CloseHandle(g_hud.thread);
        g_hud.thread = NULL;
    }
    if (g_hud.cs_init) {
        DeleteCriticalSection(&g_hud.cs);
        g_hud.cs_init = 0;
    }
}
