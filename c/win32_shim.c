#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <urlmon.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TF_SAMPLE_RATE 16000
#define TF_NUM_BUFFERS 8
#define TF_BUF_SAMPLES 640 /* 40 ms per buffer at 16 kHz (320 ms total ring) */
#define TF_BUF_BYTES (TF_BUF_SAMPLES * sizeof(int16_t))

typedef struct {
    HWAVEIN hwi;
    WAVEHDR hdrs[TF_NUM_BUFFERS];
    int16_t pcm[TF_NUM_BUFFERS][TF_BUF_SAMPLES];
    int prepared[TF_NUM_BUFFERS];
    int open;
    int recording;
    uint32_t last_mm_err;
} TfAudioState;

static TfAudioState g_audio;
static volatile LONG g_stop_requested = 0;

static BOOL WINAPI tf_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_stop_requested, 1);
        return TRUE;
    }
    return FALSE;
}

void tf_install_ctrl_handler(void) {
    InterlockedExchange(&g_stop_requested, 0);
    SetConsoleCtrlHandler(tf_ctrl_handler, TRUE);
}

int32_t tf_should_stop(void) {
    return InterlockedCompareExchange(&g_stop_requested, 0, 0) != 0 ? 1 : 0;
}

void tf_request_stop(void) {
    InterlockedExchange(&g_stop_requested, 1);
}

/* Return the UTF-8 directory containing tinyflow.exe (without trailing slash). */
size_t tf_exe_dir(uint8_t *out, size_t max_len) {
    if (out == NULL || max_len == 0) {
        return 0;
    }
    wchar_t wpath[MAX_PATH * 4];
    DWORD wlen = GetModuleFileNameW(NULL, wpath, (DWORD)(sizeof(wpath) / sizeof(wpath[0])));
    if (wlen == 0 || wlen >= (DWORD)(sizeof(wpath) / sizeof(wpath[0]))) {
        return 0;
    }
    while (wlen > 0 && wpath[wlen - 1] != L'\\' && wpath[wlen - 1] != L'/') {
        wlen--;
    }
    if (wlen > 0) {
        wlen--; /* strip trailing slash */
    }
    wpath[wlen] = L'\0';
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wpath, (int)wlen, (char *)out, (int)max_len, NULL, NULL);
    return u8len > 0 ? (size_t)u8len : 0;
}

/* Pick a sensible default TinyASR worker thread count (1..4 based on CPU cores). */
uint32_t tf_default_threads(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    DWORD n = si.dwNumberOfProcessors;
    if (n < 1) return 1;
    if (n > 4) return 4;
    return (uint32_t)n;
}

/* Returns 1 if Windows created a dedicated console window solely for this process
 * (e.g. launched via Explorer double-click, Raycast, or Start Menu shortcut),
 * and 0 if running inside an existing terminal (Git Bash, PowerShell, Windows Terminal). */
int32_t tf_is_standalone_console(void) {
    DWORD pids[4];
    DWORD count = GetConsoleProcessList(pids, 4);
    return (count <= 1) ? 1 : 0;
}

void tf_hide_console(void) {
    HWND cw = GetConsoleWindow();
    if (cw != NULL) {
        ShowWindow(cw, SW_HIDE);
    }
}

void tf_show_error_box(const uint8_t *utf8, size_t utf8_len) {
    if (utf8 == NULL || utf8_len == 0) {
        return;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, NULL, 0);
    if (wlen <= 0) {
        return;
    }
    wchar_t *wbuf = (wchar_t *)malloc((size_t)(wlen + 1) * sizeof(wchar_t));
    if (wbuf == NULL) {
        return;
    }
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, wbuf, wlen);
    if (written > 0) {
        wbuf[written] = L'\0';
        MessageBoxW(NULL, wbuf, L"tinyflow", MB_OK | MB_ICONERROR);
    }
    free(wbuf);
}

static const wchar_t *TF_RUN_SUBKEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t *TF_RUN_VALUE = L"tinyflow";

int32_t tf_autostart_is_enabled(void) {
    HKEY hkey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, TF_RUN_SUBKEY, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return 0;
    }
    DWORD type = 0;
    DWORD cb = 0;
    LONG rc = RegQueryValueExW(hkey, TF_RUN_VALUE, NULL, &type, NULL, &cb);
    RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && cb > sizeof(wchar_t)) ? 1 : 0;
}

int32_t tf_autostart_set(int32_t enable) {
    HKEY hkey = NULL;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, TF_RUN_SUBKEY, 0, KEY_SET_VALUE, &hkey);
    if (rc != ERROR_SUCCESS) {
        return (int32_t)rc;
    }
    if (enable) {
        wchar_t wpath[MAX_PATH * 4];
        DWORD wlen = GetModuleFileNameW(NULL, wpath, (DWORD)(sizeof(wpath) / sizeof(wpath[0]) - 3));
        if (wlen == 0) {
            RegCloseKey(hkey);
            return 1;
        }
        wchar_t quoted[MAX_PATH * 4 + 4];
        quoted[0] = L'"';
        memcpy(quoted + 1, wpath, (size_t)wlen * sizeof(wchar_t));
        quoted[wlen + 1] = L'"';
        quoted[wlen + 2] = L'\0';
        DWORD bytes = (DWORD)((wlen + 3) * sizeof(wchar_t));
        rc = RegSetValueExW(hkey, TF_RUN_VALUE, 0, REG_SZ, (const BYTE *)quoted, bytes);
    } else {
        rc = RegDeleteValueW(hkey, TF_RUN_VALUE);
        if (rc == ERROR_FILE_NOT_FOUND) {
            rc = ERROR_SUCCESS;
        }
    }
    RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS) ? 0 : (int32_t)rc;
}

int32_t tf_open_in_editor(const uint8_t *utf8_path, size_t utf8_len) {
    if (utf8_path == NULL || utf8_len == 0) {
        return 1;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8_path, (int)utf8_len, NULL, 0);
    if (wlen <= 0) {
        return 2;
    }
    wchar_t *wbuf = (wchar_t *)malloc((size_t)(wlen + 1) * sizeof(wchar_t));
    if (wbuf == NULL) {
        return 3;
    }
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8_path, (int)utf8_len, wbuf, wlen);
    int32_t rc = 4;
    if (written > 0) {
        wbuf[written] = L'\0';
        for (int i = 0; i < written; i++) {
            if (wbuf[i] == L'/') {
                wbuf[i] = L'\\';
            }
        }
        INT_PTR res = (INT_PTR)ShellExecuteW(NULL, L"open", wbuf, NULL, NULL, SW_SHOWNORMAL);
        if (res <= 32) {
            wchar_t *quoted = (wchar_t *)malloc((size_t)(written + 3) * sizeof(wchar_t));
            if (quoted != NULL) {
                quoted[0] = L'"';
                memcpy(quoted + 1, wbuf, (size_t)written * sizeof(wchar_t));
                quoted[written + 1] = L'"';
                quoted[written + 2] = L'\0';
                res = (INT_PTR)ShellExecuteW(NULL, L"open", L"notepad.exe", quoted, NULL, SW_SHOWNORMAL);
                free(quoted);
            }
        }
        rc = (res > 32) ? 0 : 5;
    }
    free(wbuf);
    return rc;
}

/* Native Yes/No confirmation dialog for first-run model download. Returns 1 for Yes, 0 for No. */
int32_t tf_confirm_box(const uint8_t *utf8, size_t utf8_len) {
    if (utf8 == NULL || utf8_len == 0) {
        return 0;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, NULL, 0);
    if (wlen <= 0) {
        return 0;
    }
    wchar_t *wbuf = (wchar_t *)malloc((size_t)(wlen + 1) * sizeof(wchar_t));
    if (wbuf == NULL) {
        return 0;
    }
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, wbuf, wlen);
    int32_t yes = 0;
    if (written > 0) {
        wbuf[written] = L'\0';
        int ans = MessageBoxW(NULL, wbuf, L"tinyflow - First-Time Setup", MB_YESNO | MB_ICONQUESTION);
        yes = (ans == IDYES) ? 1 : 0;
    }
    free(wbuf);
    return yes;
}

/* Download a file over HTTPS using Windows urlmon (follows redirects, respects system TLS/proxy).
 * Returns 0 on success, non-zero HRESULT/error on failure. */
int32_t tf_download_file(const uint8_t *url_utf8, size_t url_len,
                         const uint8_t *dest_utf8, size_t dest_len) {
    if (url_utf8 == NULL || url_len == 0 || dest_utf8 == NULL || dest_len == 0) {
        return 1;
    }
    int u_wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)url_utf8, (int)url_len, NULL, 0);
    int d_wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)dest_utf8, (int)dest_len, NULL, 0);
    if (u_wlen <= 0 || d_wlen <= 0) {
        return 2;
    }
    wchar_t *wurl = (wchar_t *)malloc((size_t)(u_wlen + 1) * sizeof(wchar_t));
    wchar_t *wdest = (wchar_t *)malloc((size_t)(d_wlen + 1) * sizeof(wchar_t));
    if (wurl == NULL || wdest == NULL) {
        free(wurl);
        free(wdest);
        return 3;
    }
    int uw = MultiByteToWideChar(CP_UTF8, 0, (const char *)url_utf8, (int)url_len, wurl, u_wlen);
    int dw = MultiByteToWideChar(CP_UTF8, 0, (const char *)dest_utf8, (int)dest_len, wdest, d_wlen);
    int32_t rc = 4;
    if (uw > 0 && dw > 0) {
        wurl[uw] = L'\0';
        wdest[dw] = L'\0';
        for (int i = 0; i < dw; i++) {
            if (wdest[i] == L'/') {
                wdest[i] = L'\\';
            }
        }
        HRESULT hr = URLDownloadToFileW(NULL, wurl, wdest, 0, NULL);
        rc = SUCCEEDED(hr) ? 0 : (int32_t)hr;
    }
    free(wurl);
    free(wdest);
    return rc;
}

void tf_delete_file(const uint8_t *utf8_path, size_t utf8_len) {
    if (utf8_path == NULL || utf8_len == 0) {
        return;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8_path, (int)utf8_len, NULL, 0);
    if (wlen <= 0) {
        return;
    }
    wchar_t *wbuf = (wchar_t *)malloc((size_t)(wlen + 1) * sizeof(wchar_t));
    if (wbuf == NULL) {
        return;
    }
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8_path, (int)utf8_len, wbuf, wlen);
    if (written > 0) {
        wbuf[written] = L'\0';
        for (int i = 0; i < written; i++) {
            if (wbuf[i] == L'/') {
                wbuf[i] = L'\\';
            }
        }
        DeleteFileW(wbuf);
    }
    free(wbuf);
}

uint32_t tf_audio_device_count(void) {
    return (uint32_t)waveInGetNumDevs();
}

uint32_t tf_audio_last_error(void) {
    return g_audio.last_mm_err;
}

static void tf_audio_cleanup(void) {
    if (!g_audio.open) {
        return;
    }
    if (g_audio.recording) {
        waveInStop(g_audio.hwi);
        waveInReset(g_audio.hwi);
        g_audio.recording = 0;
    }
    for (int i = 0; i < TF_NUM_BUFFERS; i++) {
        if (g_audio.prepared[i]) {
            waveInUnprepareHeader(g_audio.hwi, &g_audio.hdrs[i], sizeof(WAVEHDR));
            g_audio.prepared[i] = 0;
        }
    }
    waveInClose(g_audio.hwi);
    g_audio.hwi = NULL;
    g_audio.open = 0;
}

/* Open default microphone at 16 kHz, 16-bit mono PCM and begin recording.
 * Returns 0 on success, or non-zero MMRESULT error code on failure. */
int32_t tf_audio_start(void) {
    tf_audio_cleanup();
    memset(&g_audio, 0, sizeof(g_audio));

    if (waveInGetNumDevs() == 0) {
        g_audio.last_mm_err = MMSYSERR_NODRIVER;
        return (int32_t)MMSYSERR_NODRIVER;
    }

    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 1;
    wfx.nSamplesPerSec = TF_SAMPLE_RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = (WORD)(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    MMRESULT res = waveInOpen(&g_audio.hwi, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    if (res != MMSYSERR_NOERROR) {
        g_audio.last_mm_err = (uint32_t)res;
        return (int32_t)res;
    }
    g_audio.open = 1;

    for (int i = 0; i < TF_NUM_BUFFERS; i++) {
        memset(&g_audio.hdrs[i], 0, sizeof(WAVEHDR));
        g_audio.hdrs[i].lpData = (LPSTR)g_audio.pcm[i];
        g_audio.hdrs[i].dwBufferLength = TF_BUF_BYTES;

        res = waveInPrepareHeader(g_audio.hwi, &g_audio.hdrs[i], sizeof(WAVEHDR));
        if (res != MMSYSERR_NOERROR) {
            g_audio.last_mm_err = (uint32_t)res;
            tf_audio_cleanup();
            return (int32_t)res;
        }
        g_audio.prepared[i] = 1;

        res = waveInAddBuffer(g_audio.hwi, &g_audio.hdrs[i], sizeof(WAVEHDR));
        if (res != MMSYSERR_NOERROR) {
            g_audio.last_mm_err = (uint32_t)res;
            tf_audio_cleanup();
            return (int32_t)res;
        }
    }

    res = waveInStart(g_audio.hwi);
    if (res != MMSYSERR_NOERROR) {
        g_audio.last_mm_err = (uint32_t)res;
        tf_audio_cleanup();
        return (int32_t)res;
    }
    g_audio.recording = 1;
    return 0;
}

/* Drain completed WinMM buffers into `out` as normalized f32 [-1.0, 1.0].
 * Re-queues buffers while recording. Returns number of samples written. */
size_t tf_audio_drain_f32(float *out, size_t max_samples) {
    if (!g_audio.open || out == NULL || max_samples == 0) {
        return 0;
    }
    size_t written = 0;
    for (int i = 0; i < TF_NUM_BUFFERS; i++) {
        WAVEHDR *hdr = &g_audio.hdrs[i];
        if ((hdr->dwFlags & WHDR_DONE) == 0) {
            continue;
        }
        size_t count = (size_t)(hdr->dwBytesRecorded / sizeof(int16_t));
        if (written + count > max_samples) {
            break;
        }
        const int16_t *src = g_audio.pcm[i];
        for (size_t s = 0; s < count; s++) {
            out[written + s] = (float)src[s] / 32768.0f;
        }
        written += count;
        hdr->dwBytesRecorded = 0;

        if (g_audio.recording) {
            hdr->dwFlags &= ~WHDR_DONE;
            MMRESULT res = waveInAddBuffer(g_audio.hwi, hdr, sizeof(WAVEHDR));
            if (res != MMSYSERR_NOERROR) {
                g_audio.last_mm_err = (uint32_t)res;
            }
        } else {
            hdr->dwFlags &= ~WHDR_DONE;
        }
    }
    return written;
}

/* Stop recording, drain any final partial buffer into `out`, and close device.
 * Returns number of final samples written into `out`. */
size_t tf_audio_stop_and_drain_f32(float *out, size_t max_samples) {
    if (!g_audio.open) {
        return 0;
    }
    if (g_audio.recording) {
        waveInStop(g_audio.hwi);
        waveInReset(g_audio.hwi);
        g_audio.recording = 0;
    }
    size_t final_samples = tf_audio_drain_f32(out, max_samples);
    tf_audio_cleanup();
    return final_samples;
}

/* Hotkey modes:
 *   0 = Right Alt (VK_RMENU)
 *   1 = Right Ctrl (VK_RCONTROL)
 *   2 = F9 (VK_F9)
 *   3 = Ctrl+Space (VK_CONTROL + VK_SPACE)
 */
int32_t tf_hotkey_down(int32_t mode) {
    switch (mode) {
        case 0:
            return (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0 ? 1 : 0;
        case 1:
            return (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0 ? 1 : 0;
        case 2:
            return (GetAsyncKeyState(VK_F9) & 0x8000) != 0 ? 1 : 0;
        case 3:
            return ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
                    (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) ? 1 : 0;
        default:
            return 0;
    }
}

void tf_sleep_ms(uint32_t ms) {
    Sleep((DWORD)ms);
}

static int32_t tf_set_clipboard_utf16(const wchar_t *wbuf, int wlen) {
    size_t bytes = (size_t)wlen * sizeof(wchar_t);
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hmem == NULL) {
        return 1;
    }
    void *dst = GlobalLock(hmem);
    if (dst == NULL) {
        GlobalFree(hmem);
        return 2;
    }
    memcpy(dst, wbuf, bytes);
    GlobalUnlock(hmem);

    int opened = 0;
    for (int attempt = 0; attempt < 10; attempt++) {
        if (OpenClipboard(NULL)) {
            opened = 1;
            break;
        }
        Sleep(10);
    }
    if (!opened) {
        GlobalFree(hmem);
        return 3;
    }

    EmptyClipboard();
    if (SetClipboardData(CF_UNICODETEXT, hmem) == NULL) {
        CloseClipboard();
        GlobalFree(hmem);
        return 4;
    }
    /* Clipboard now owns hmem; do not free it. */
    CloseClipboard();
    return 0;
}

static void tf_send_key_combo(WORD mod_vk, DWORD mod_flags, WORD key_vk, DWORD key_flags) {
    INPUT inputs[4];
    memset(inputs, 0, sizeof(inputs));

    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = mod_vk;
    inputs[0].ki.dwFlags = mod_flags;

    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = key_vk;
    inputs[1].ki.dwFlags = key_flags;

    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = key_vk;
    inputs[2].ki.dwFlags = key_flags | KEYEVENTF_KEYUP;

    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = mod_vk;
    inputs[3].ki.dwFlags = mod_flags | KEYEVENTF_KEYUP;

    SendInput(4, inputs, sizeof(INPUT));
}

static void tf_type_utf16(const wchar_t *wbuf, int wlen_no_nul) {
    INPUT batch[64];
    int i = 0;
    while (i < wlen_no_nul) {
        int n = 0;
        while (i < wlen_no_nul && n <= 62) {
            wchar_t ch = wbuf[i++];
            if (ch == L'\r') {
                continue;
            }
            if (ch == L'\n') {
                memset(&batch[n], 0, sizeof(INPUT));
                batch[n].type = INPUT_KEYBOARD;
                batch[n].ki.wVk = VK_RETURN;
                n++;
                memset(&batch[n], 0, sizeof(INPUT));
                batch[n].type = INPUT_KEYBOARD;
                batch[n].ki.wVk = VK_RETURN;
                batch[n].ki.dwFlags = KEYEVENTF_KEYUP;
                n++;
            } else {
                memset(&batch[n], 0, sizeof(INPUT));
                batch[n].type = INPUT_KEYBOARD;
                batch[n].ki.wScan = ch;
                batch[n].ki.dwFlags = KEYEVENTF_UNICODE;
                n++;
                memset(&batch[n], 0, sizeof(INPUT));
                batch[n].type = INPUT_KEYBOARD;
                batch[n].ki.wScan = ch;
                batch[n].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
                n++;
            }
        }
        if (n > 0) {
            SendInput((UINT)n, batch, sizeof(INPUT));
        }
    }
}

/* Inject UTF-8 text into the currently focused window.
 * paste_mode:
 *   0 = clipboard + Ctrl+V
 *   1 = clipboard + Shift+Insert (ideal for Git Bash / mintty)
 *   2 = SendInput KEYEVENTF_UNICODE direct typing (does not touch clipboard)
 * Returns 0 on success, non-zero on failure.
 */
int32_t tf_inject_text(const uint8_t *utf8, size_t utf8_len, int32_t paste_mode) {
    if (utf8 == NULL || utf8_len == 0) {
        return 0;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, NULL, 0);
    if (wlen <= 0) {
        return 10;
    }

    wchar_t *wbuf = (wchar_t *)malloc((size_t)(wlen + 1) * sizeof(wchar_t));
    if (wbuf == NULL) {
        return 11;
    }
    int written = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)utf8_len, wbuf, wlen);
    if (written <= 0) {
        free(wbuf);
        return 12;
    }
    wbuf[written] = L'\0';

    /* Let any just-released hotkey modifier keys settle before sending input. */
    Sleep(30);

    int32_t rc = 0;
    if (paste_mode == 2) {
        tf_type_utf16(wbuf, written);
    } else {
        rc = tf_set_clipboard_utf16(wbuf, written + 1);
        if (rc == 0) {
            Sleep(20);
            if (paste_mode == 1) {
                tf_send_key_combo(VK_SHIFT, 0, VK_INSERT, KEYEVENTF_EXTENDEDKEY);
            } else {
                tf_send_key_combo(VK_CONTROL, 0, (WORD)'V', 0);
            }
        }
    }

    free(wbuf);
    return rc;
}
