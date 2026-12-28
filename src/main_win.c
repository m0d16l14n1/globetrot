/* SPDX-License-Identifier: MIT
 * Windows backend for globetrot: tap Globe/Fn alone to switch keyboard layout,
 * hold Globe/Fn with another key for normal Fn behaviour.
 *
 * A windowed program: it never opens a terminal. It shows one icon next to the
 * clock (globetrot --no-tray hides it) and writes to a terminal only when it was
 * started from one with an option that prints something.
 *
 * Uses the same deterministic state machine (globe_sm.c) as Linux.
 * Receives Apple MTP / Magic Keyboard Vendor HID reports (Usage Page 0x00FF,
 * Usage 0x0003) and standard keyboard/mouse Raw Input via RIDEV_INPUTSINK.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <windowsx.h>
#include <hidusage.h>
#include <hidsdi.h>
#include <hidpi.h>

/* imm.h defines MOD_ALT/MOD_SHIFT macros that collide with keycodes.h enums. */
#undef MOD_ALT
#undef MOD_SHIFT

#include "globe_config.h"
#include "globe_sm.h"
#include "keycodes.h"
#include "../win/resource.h"
#include "win_version.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GT_WIN_TIMER_ID 1u
#define GT_WIN_TIMER_TRAY 2u
#define GT_WIN_CLASS    "GlobetrotHiddenWindow"
#define GT_WIN_MUTEX    "Local\\GlobetrotSingletonMutex"
#define GT_RUN_KEY      "Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define GT_RUN_OFF_KEY  "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define GT_RUN_VALUE    "globetrot"
#define GT_SETTINGS_KEY "Software\\globetrot"
#define GT_HIDE_VALUE   "HideIcon"
#define GT_THEME_KEY    "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"

#define GT_WM_TRAY      (WM_APP + 1) /* the icon was clicked */
#define GT_WM_SHOW_ICON (WM_APP + 2) /* wParam: 1 show, 0 hide (from another globetrot.exe) */

/* Apple Vendor HID usage for the Fn / Globe key (AppleMtpHid & Magic Keyboard). */
#define APPLE_HID_USAGE_PAGE_VENDOR  0x00FFu
#define APPLE_HID_USAGE_FN_GLOBE     0x0003u
/* Apple MTP raw Report ID 0x01 byte 9 bit 1 (0x02) when parsed without HidP. */
#define APPLE_MTP_REPORT_ID_KBD      0x01u
#define APPLE_MTP_FN_BYTE_INDEX      9u
#define APPLE_MTP_FN_BIT_MASK        0x02u

typedef enum {
    GT_WIN_SWITCH_SENDINPUT = 0, /* Win+Space (works across UWP, WinUI, Win32) */
    GT_WIN_SWITCH_WM        = 1, /* WM_INPUTLANGCHANGEREQUEST to foreground */
} gt_win_switch_method_t;

static globe_sm_t             g_sm;
static LARGE_INTEGER          g_qpc_freq;
static bool                   g_verbose       = false;
static bool                   g_fn_down       = false;
static gt_win_switch_method_t g_switch_method = GT_WIN_SWITCH_SENDINPUT;
static HWND                   g_hwnd          = NULL;
static bool                   g_enabled       = true;
static bool                   g_icon_wanted   = true;
static bool                   g_icon_there    = false;
static HICON                  g_icon          = NULL;
static UINT                   g_msg_taskbar   = 0;
static globe_config_t         g_cfg;
/* The options "Start with Windows" has to repeat, e.g. ' --method wm'. */
static char                   g_run_args[MAX_PATH + 96];

/* ------------------------------------------------------------------ output */

typedef enum {
    SAY_NOTE,  /* printed when there is somewhere to print, otherwise dropped */
    SAY_INFO,  /* the user asked for it: a message box when there is no terminal */
    SAY_ERROR, /* the same, on stderr */
} say_t;

static bool std_usable(DWORD which)
{
    HANDLE h = GetStdHandle(which);
    return h != NULL && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

/* A windowed program has no terminal. Use a redirected handle, else the terminal it was
 * started from. Only ever called when there is something to print: a program that joins a
 * terminal is ended together with it. */
static bool have_output(void)
{
    static int state = -1;

    if (state < 0) {
        bool out = std_usable(STD_OUTPUT_HANDLE);
        bool err = std_usable(STD_ERROR_HANDLE);
        if ((!out || !err) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            if (!out)
                out = freopen("CONOUT$", "w", stdout) != NULL;
            if (!err)
                err = freopen("CONOUT$", "w", stderr) != NULL;
        }
        state = out && err;
    }
    return state == 1;
}

static void say(say_t kind, const char *fmt, ...)
{
    char text[2048];
    DWORD session = 0;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    if (have_output()) {
        FILE *f = kind == SAY_ERROR ? stderr : stdout;
        fputs(text, f);
        fflush(f);
        return;
    }
    /* Session 0 (services) has nobody who could close a message box. */
    if (kind == SAY_NOTE || !ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0)
        return;
    MessageBoxA(NULL, text, "globetrot", MB_OK | MB_SETFOREGROUND |
                (kind == SAY_ERROR ? MB_ICONERROR : MB_ICONINFORMATION));
}

static uint64_t now_ns(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    if (g_qpc_freq.QuadPart <= 0)
        return 0;
    uint64_t sec = (uint64_t)c.QuadPart / (uint64_t)g_qpc_freq.QuadPart;
    uint64_t rem = (uint64_t)c.QuadPart % (uint64_t)g_qpc_freq.QuadPart;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / (uint64_t)g_qpc_freq.QuadPart;
}

/* Map Windows virtual key + flags to Linux evdev KEY_* for globe_sm. */
static uint16_t vk_to_evdev(USHORT vk, USHORT flags)
{
    bool e0 = (flags & RI_KEY_E0) != 0;

    switch (vk) {
    case VK_ESCAPE:     return KEY_ESC;
    case '1':           return KEY_1;
    case '2':           return KEY_2;
    case '3':           return KEY_3;
    case '4':           return KEY_4;
    case '5':           return KEY_5;
    case '6':           return KEY_6;
    case '7':           return KEY_7;
    case '8':           return KEY_8;
    case '9':           return KEY_9;
    case '0':           return KEY_0;
    case VK_OEM_MINUS:  return KEY_MINUS;
    case VK_OEM_PLUS:   return KEY_EQUAL;
    case VK_BACK:       return KEY_BACKSPACE;
    case VK_TAB:        return KEY_TAB;
    case 'Q':           return KEY_Q;
    case 'W':           return KEY_W;
    case 'E':           return KEY_E;
    case 'R':           return KEY_R;
    case 'T':           return KEY_T;
    case 'Y':           return KEY_Y;
    case 'U':           return KEY_U;
    case 'I':           return KEY_I;
    case 'O':           return KEY_O;
    case 'P':           return KEY_P;
    case VK_OEM_4:      return KEY_LEFTBRACE;
    case VK_OEM_6:      return KEY_RIGHTBRACE;
    case VK_RETURN:     return e0 ? KEY_KPENTER : KEY_ENTER;
    case VK_CONTROL:    return e0 ? KEY_RIGHTCTRL : KEY_LEFTCTRL;
    case VK_LCONTROL:   return KEY_LEFTCTRL;
    case VK_RCONTROL:   return KEY_RIGHTCTRL;
    case 'A':           return KEY_A;
    case 'S':           return KEY_S;
    case 'D':           return KEY_D;
    case 'F':           return KEY_F;
    case 'G':           return KEY_G;
    case 'H':           return KEY_H;
    case 'J':           return KEY_J;
    case 'K':           return KEY_K;
    case 'L':           return KEY_L;
    case VK_OEM_1:      return KEY_SEMICOLON;
    case VK_OEM_7:      return KEY_APOSTROPHE;
    case VK_OEM_3:      return KEY_GRAVE;
    case VK_SHIFT:      return KEY_LEFTSHIFT;
    case VK_LSHIFT:     return KEY_LEFTSHIFT;
    case VK_RSHIFT:     return KEY_RIGHTSHIFT;
    case VK_OEM_5:      return KEY_BACKSLASH;
    case 'Z':           return KEY_Z;
    case 'X':           return KEY_X;
    case 'C':           return KEY_C;
    case 'V':           return KEY_V;
    case 'B':           return KEY_B;
    case 'N':           return KEY_N;
    case 'M':           return KEY_M;
    case VK_OEM_COMMA:  return KEY_COMMA;
    case VK_OEM_PERIOD: return KEY_DOT;
    case VK_OEM_2:      return KEY_SLASH;
    case VK_MENU:       return e0 ? KEY_RIGHTALT : KEY_LEFTALT;
    case VK_LMENU:      return KEY_LEFTALT;
    case VK_RMENU:      return KEY_RIGHTALT;
    case VK_SPACE:      return KEY_SPACE;
    case VK_CAPITAL:    return KEY_CAPSLOCK;
    case VK_LWIN:       return KEY_LEFTMETA;
    case VK_RWIN:       return KEY_RIGHTMETA;
    case VK_F1:         return KEY_F1;
    case VK_F2:         return KEY_F2;
    case VK_F3:         return KEY_F3;
    case VK_F4:         return KEY_F4;
    case VK_F5:         return KEY_F5;
    case VK_F6:         return KEY_F6;
    case VK_F7:         return KEY_F7;
    case VK_F8:         return KEY_F8;
    case VK_F9:         return KEY_F9;
    case VK_F10:        return KEY_F10;
    case VK_F11:        return KEY_F11;
    case VK_F12:        return KEY_F12;
    case VK_HOME:       return KEY_HOME;
    case VK_UP:         return KEY_UP;
    case VK_PRIOR:      return KEY_PAGEUP;
    case VK_LEFT:       return KEY_LEFT;
    case VK_RIGHT:      return KEY_RIGHT;
    case VK_END:        return KEY_END;
    case VK_DOWN:       return KEY_DOWN;
    case VK_NEXT:       return KEY_PAGEDOWN;
    case VK_INSERT:     return KEY_INSERT;
    case VK_DELETE:     return KEY_DELETE;
    case VK_VOLUME_MUTE: return KEY_MUTE;
    case VK_VOLUME_DOWN: return KEY_VOLUMEDOWN;
    case VK_VOLUME_UP:   return KEY_VOLUMEUP;
    default:            return KEY_F24; /* non-zero sentinel cancels solo tap */
    }
}

static void send_chord_two(WORD mod_vk, WORD key_vk)
{
    INPUT in[4];
    memset(in, 0, sizeof(in));

    in[0].type       = INPUT_KEYBOARD;
    in[0].ki.wVk     = mod_vk;

    in[1].type       = INPUT_KEYBOARD;
    in[1].ki.wVk     = key_vk;

    in[2].type       = INPUT_KEYBOARD;
    in[2].ki.wVk     = key_vk;
    in[2].ki.dwFlags = KEYEVENTF_KEYUP;

    in[3].type       = INPUT_KEYBOARD;
    in[3].ki.wVk     = mod_vk;
    in[3].ki.dwFlags = KEYEVENTF_KEYUP;

    SendInput(4, in, sizeof(INPUT));
}

static void switch_windows_layout(void)
{
    if (g_switch_method == GT_WIN_SWITCH_WM) {
        HWND fg = GetForegroundWindow();
        if (fg != NULL) {
            PostMessageA(fg, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)HKL_NEXT);
            return;
        }
    }
    /* Win+Space switches the active input language across all Windows 11 apps. */
    send_chord_two(VK_LWIN, VK_SPACE);
}

static void run_command_async(const char *cmd)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmdline[GT_MAX_ACTION_LEN + 32];

    if (!cmd || !cmd[0])
        return;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    snprintf(cmdline, sizeof(cmdline), "cmd.exe /c %s", cmd);
    if (CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static void dispatch_batch(const globe_out_batch_t *out)
{
    if (!g_enabled)
        return;
    for (size_t i = 0; i < out->count; i++) {
        const globe_out_event_t *ev = &out->events[i];
        switch (ev->type) {
        case GLOBE_OUT_IPC_TAP:
        case GLOBE_OUT_IPC_DOUBLE_TAP:
            if (g_verbose) {
                say(SAY_NOTE, "globetrot: %s (mode=%d, %u ms)\n",
                    ev->type == GLOBE_OUT_IPC_TAP ? "TAP" : "DOUBLE_TAP",
                        (int)ev->tap_mode, (unsigned)ev->elapsed_ms);
            }
            if (ev->tap_mode == GLOBE_TAP_LAYOUT || ev->tap_mode == GLOBE_TAP_BOTH) {
                switch_windows_layout();
            } else if (ev->tap_mode == GLOBE_TAP_EMOJI) {
                send_chord_two(VK_LWIN, VK_OEM_PERIOD);
            } else if (ev->tap_mode == GLOBE_TAP_COMMAND) {
                run_command_async(ev->action);
            }
            break;
        case GLOBE_OUT_IPC_DEBOUNCED:
            if (g_verbose)
                say(SAY_NOTE, "globetrot: held past timeout (%u ms)\n",
                        (unsigned)ev->elapsed_ms);
            break;
        case GLOBE_OUT_IPC_CANCELLED:
            if (g_verbose)
                say(SAY_NOTE, "globetrot: tap cancelled\n");
            break;
        default:
            break;
        }
    }
}

static void update_timer(uint64_t ts)
{
    globe_out_batch_t out;
    int32_t next_ms = globe_sm_tick(&g_sm, ts, &out);
    dispatch_batch(&out);
    if (next_ms > 0 && g_hwnd != NULL) {
        SetTimer(g_hwnd, GT_WIN_TIMER_ID, (UINT)next_ms, NULL);
    } else if (g_hwnd != NULL) {
        KillTimer(g_hwnd, GT_WIN_TIMER_ID);
    }
}

static void handle_fn_state(bool down, uint64_t ts)
{
    if (down == g_fn_down)
        return;
    g_fn_down = down;
    if (g_verbose)
        say(SAY_NOTE, "globetrot: Fn/Globe %s\n", down ? "DOWN" : "UP");

    globe_out_batch_t out;
    globe_sm_handle_key(&g_sm, g_sm.cfg.globe_keycode, down ? 1 : 0, ts, &out);
    dispatch_batch(&out);
    update_timer(ts);
}

/* Parse Raw HID packet for Apple Vendor Usage Page 0x00FF / Usage 0x0003 (Fn). */
static void handle_raw_hid(const RAWINPUT *raw, uint64_t ts)
{
    UINT pp_size = 0;
    if (GetRawInputDeviceInfoA(raw->header.hDevice, RIDI_PREPARSEDDATA,
                               NULL, &pp_size) == 0 && pp_size > 0) {
        PHIDP_PREPARSED_DATA pp = (PHIDP_PREPARSED_DATA)malloc(pp_size);
        if (pp != NULL) {
            if (GetRawInputDeviceInfoA(raw->header.hDevice, RIDI_PREPARSEDDATA,
                                       pp, &pp_size) == pp_size) {
                HIDP_CAPS caps;
                if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                    const BYTE *rep = raw->data.hid.bRawData;
                    for (DWORD r = 0; r < raw->data.hid.dwCount; r++) {
                        USAGE usages[16];
                        ULONG count = 16;
                        NTSTATUS st = HidP_GetUsages(
                            HidP_Input, APPLE_HID_USAGE_PAGE_VENDOR, 0,
                            usages, &count, pp,
                            (PCHAR)(rep + (size_t)r * raw->data.hid.dwSizeHid),
                            raw->data.hid.dwSizeHid);
                        if (st == HIDP_STATUS_SUCCESS) {
                            bool down = false;
                            for (ULONG u = 0; u < count; u++) {
                                if (usages[u] == APPLE_HID_USAGE_FN_GLOBE) {
                                    down = true;
                                    break;
                                }
                            }
                            handle_fn_state(down, ts);
                            free(pp);
                            return;
                        }
                    }
                }
            }
            free(pp);
        }
    }

    /* Direct fallback for AppleMtpHid 10-byte Report ID 0x01 (byte 9 bit 1). */
    if (raw->data.hid.dwSizeHid >= 10u && raw->data.hid.dwCount >= 1u) {
        const BYTE *rep = raw->data.hid.bRawData;
        if (rep[0] == APPLE_MTP_REPORT_ID_KBD) {
            bool down = (rep[APPLE_MTP_FN_BYTE_INDEX] & APPLE_MTP_FN_BIT_MASK) != 0;
            handle_fn_state(down, ts);
        }
    }
}

static void handle_raw_input(HRAWINPUT handle)
{
    UINT size = 0;
    if (GetRawInputData(handle, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0)
        return;

    BYTE stack_buf[512];
    BYTE *buf = (size <= sizeof(stack_buf)) ? stack_buf : (BYTE *)malloc(size);
    if (!buf)
        return;

    if (GetRawInputData(handle, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
        const RAWINPUT *raw = (const RAWINPUT *)buf;
        uint64_t ts = now_ns();

        if (raw->header.dwType == RIM_TYPEHID) {
            handle_raw_hid(raw, ts);
        } else if (raw->header.dwType == RIM_TYPEKEYBOARD) {
            /* Ignore our own synthesized Win+Space SendInput events (hDevice == NULL). */
            if (raw->header.hDevice != NULL) {
                bool up = (raw->data.keyboard.Flags & RI_KEY_BREAK) != 0;
                uint16_t code = vk_to_evdev(raw->data.keyboard.VKey,
                                            raw->data.keyboard.Flags);
                globe_out_batch_t out;
                globe_sm_handle_key(&g_sm, code, up ? 0 : 1, ts, &out);
                dispatch_batch(&out);
                update_timer(ts);
            }
        } else if (raw->header.dwType == RIM_TYPEMOUSE) {
            USHORT bf = raw->data.mouse.usButtonFlags;
            globe_out_batch_t out;
            if (bf & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN |
                      RI_MOUSE_MIDDLE_BUTTON_DOWN)) {
                globe_sm_handle_pointer_btn(&g_sm, BTN_LEFT, 1, ts, &out);
                dispatch_batch(&out);
                update_timer(ts);
            } else if (bf & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) {
                SHORT delta = (SHORT)raw->data.mouse.usButtonData;
                globe_sm_handle_pointer_scroll(&g_sm, REL_WHEEL, (int32_t)delta, ts, &out);
                dispatch_batch(&out);
                update_timer(ts);
            }
        }
    }
    if (buf != stack_buf)
        free(buf);
}

/* -------------------------------------------------------------- registry */

static bool reg_get_dword(HKEY root, const char *path, const char *name, DWORD *value)
{
    DWORD size = sizeof(*value);
    return RegGetValueA(root, path, name, RRF_RT_REG_DWORD, NULL, value, &size) == ERROR_SUCCESS;
}

static bool icon_hidden(void)
{
    DWORD v = 0;
    return reg_get_dword(HKEY_CURRENT_USER, GT_SETTINGS_KEY, GT_HIDE_VALUE, &v) && v != 0;
}

static void remember_icon(bool show)
{
    DWORD v = show ? 0 : 1;
    RegSetKeyValueA(HKEY_CURRENT_USER, GT_SETTINGS_KEY, GT_HIDE_VALUE, REG_DWORD, &v, sizeof(v));
}

/* "Start with Windows" is an entry in the user's Run key; the Startup page of Settings and Task
 * Manager switch it off by a mark in a second place (first byte odd). */
static bool startup_enabled(void)
{
    BYTE mark[12] = {0};
    DWORD size = sizeof(mark);

    if (RegGetValueA(HKEY_CURRENT_USER, GT_RUN_KEY, GT_RUN_VALUE, RRF_RT_REG_SZ, NULL, NULL, NULL) !=
        ERROR_SUCCESS)
        return false;
    if (RegGetValueA(HKEY_CURRENT_USER, GT_RUN_OFF_KEY, GT_RUN_VALUE, RRF_RT_REG_BINARY, NULL, mark,
                     &size) == ERROR_SUCCESS && size > 0 && (mark[0] & 1u) != 0)
        return false;
    return true;
}

static LONG set_startup(bool on)
{
    LONG rc;

    if (on) {
        char exe[MAX_PATH];
        char val[MAX_PATH + sizeof(g_run_args) + 8];
        DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));

        if (len == 0 || len >= sizeof(exe))
            return ERROR_BAD_PATHNAME;
        snprintf(val, sizeof(val), "\"%s\"%s", exe, g_run_args);
        rc = RegSetKeyValueA(HKEY_CURRENT_USER, GT_RUN_KEY, GT_RUN_VALUE, REG_SZ, val,
                             (DWORD)(strlen(val) + 1));
        if (rc == ERROR_SUCCESS)
            RegDeleteKeyValueA(HKEY_CURRENT_USER, GT_RUN_OFF_KEY, GT_RUN_VALUE);
        return rc;
    }
    rc = RegDeleteKeyValueA(HKEY_CURRENT_USER, GT_RUN_KEY, GT_RUN_VALUE);
    return rc == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : rc;
}

static int manage_startup(bool install)
{
    LONG rc = set_startup(install);

    if (rc != ERROR_SUCCESS) {
        say(SAY_ERROR, "globetrot: could not change the Run entry (error %ld)\n", rc);
        return 1;
    }
    say(SAY_NOTE, install ? "globetrot: starts with Windows\n" : "globetrot: no longer starts with Windows\n");
    return 0;
}

/* ------------------------------------------------------------------ icon */

static int taskbar_icon_id(void)
{
    DWORD light = 0;
    reg_get_dword(HKEY_CURRENT_USER, GT_THEME_KEY, "SystemUsesLightTheme", &light);
    if (light != 0)
        return g_enabled ? IDI_BLACK : IDI_BLACK_OFF;
    return g_enabled ? IDI_WHITE : IDI_WHITE_OFF;
}

/* Bring the icon next to the clock in line with g_icon_wanted, g_enabled and the theme. */
static void update_icon(void)
{
    NOTIFYICONDATAA nid;
    HICON old = g_icon;
    UINT dpi;

    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    KillTimer(g_hwnd, GT_WIN_TIMER_TRAY);

    if (!g_icon_wanted) {
        if (g_icon_there)
            Shell_NotifyIconA(NIM_DELETE, &nid);
        g_icon_there = false;
        return;
    }

    dpi = GetDpiForWindow(g_hwnd);
    if (dpi == 0)
        dpi = 96;
    g_icon = (HICON)LoadImageA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(taskbar_icon_id()), IMAGE_ICON,
                               GetSystemMetricsForDpi(SM_CXSMICON, dpi),
                               GetSystemMetricsForDpi(SM_CYSMICON, dpi), 0);
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = GT_WM_TRAY;
    nid.hIcon = g_icon;
    snprintf(nid.szTip, sizeof(nid.szTip), "%s",
             g_enabled ? "globetrot: tap Globe to switch the layout" : "globetrot: off");

    if (g_icon_there && !Shell_NotifyIconA(NIM_MODIFY, &nid))
        g_icon_there = false;
    if (!g_icon_there) {
        if (Shell_NotifyIconA(NIM_ADD, &nid)) {
            g_icon_there = true;
            nid.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconA(NIM_SETVERSION, &nid);
        } else {
            /* The taskbar can be too busy right after logging in. */
            SetTimer(g_hwnd, GT_WIN_TIMER_TRAY, 5000, NULL);
        }
    }
    if (old != NULL)
        DestroyIcon(old);
}

static void show_menu(int x, int y)
{
    HMENU menu = CreatePopupMenu();

    if (menu == NULL)
        return;
    AppendMenuA(menu, MF_STRING | (g_enabled ? MF_CHECKED : 0), IDM_ENABLED,
                "&Tap Globe to switch the layout");
    AppendMenuA(menu, MF_STRING | (startup_enabled() ? MF_CHECKED : 0), IDM_STARTUP,
                "&Start with Windows");
    AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(menu, MF_STRING, IDM_HIDE, "&Hide this icon");
    AppendMenuA(menu, MF_STRING, IDM_QUIT, "&Quit globetrot");
    /* Without this the menu stays open when the user clicks somewhere else. */
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, 0, g_hwnd, NULL);
    PostMessageA(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static void handle_command(int id)
{
    switch (id) {
    case IDM_ENABLED:
        g_enabled = !g_enabled;
        update_icon();
        break;
    case IDM_STARTUP:
        if (set_startup(!startup_enabled()) != ERROR_SUCCESS)
            MessageBeep(MB_ICONERROR);
        break;
    case IDM_HIDE:
        g_icon_wanted = false;
        remember_icon(false);
        update_icon();
        break;
    case IDM_QUIT:
        DestroyWindow(g_hwnd);
        break;
    default:
        break;
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_msg_taskbar && msg != 0) { /* Explorer was started (again) */
        g_icon_there = false;
        update_icon();
        return 0;
    }

    switch (msg) {
    case WM_INPUT:
        handle_raw_input((HRAWINPUT)lp);
        return 0;
    case WM_TIMER:
        if (wp == GT_WIN_TIMER_ID)
            update_timer(now_ns());
        else if (wp == GT_WIN_TIMER_TRAY)
            update_icon();
        return 0;
    case GT_WM_TRAY:
        switch (LOWORD(lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case WM_CONTEXTMENU:
            show_menu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
            break;
        default:
            break;
        }
        return 0;
    case GT_WM_SHOW_ICON:
        g_icon_wanted = wp != 0;
        update_icon();
        return 0;
    case WM_COMMAND:
        handle_command(LOWORD(wp));
        return 0;
    case WM_SETTINGCHANGE:
        if (lp != 0 && strcmp((const char *)lp, "ImmersiveColorSet") == 0)
            update_icon();
        return 0;
    case WM_DPICHANGED:
        update_icon();
        return 0;
    case WM_DESTROY:
        g_icon_wanted = false;
        update_icon();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

/* ------------------------------------------------------ the running program */

/* Up to 0.4.0 the window was a message-only one, which FindWindow does not see. */
static HWND running_window(void)
{
    HWND w = FindWindowA(GT_WIN_CLASS, NULL);
    return w != NULL ? w : FindWindowExA(HWND_MESSAGE, NULL, GT_WIN_CLASS, NULL);
}

static int quit_running(void)
{
    bool stopped = false;
    HWND w;

    while ((w = running_window()) != NULL) {
        DWORD pid = 0, rc = WAIT_FAILED;
        HANDLE proc;

        GetWindowThreadProcessId(w, &pid);
        proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (PostMessageA(w, WM_CLOSE, 0, 0) && proc != NULL)
            rc = WaitForSingleObject(proc, 5000);
        if (proc != NULL)
            CloseHandle(proc);
        if (rc != WAIT_OBJECT_0) {
            say(SAY_ERROR, "globetrot: the running program (process %lu) did not stop\n", pid);
            return 1;
        }
        stopped = true;
    }
    say(SAY_NOTE, stopped ? "globetrot: stopped\n" : "globetrot: was not running\n");
    return 0;
}

static void print_usage(void)
{
    say(SAY_INFO,
        "Usage: globetrot [options]\n"
        "  --config <path>      Settings file (default %%APPDATA%%\\globetrot.conf, if there is one)\n"
        "  --timeout <ms>       Longest press that counts as a tap (default 400)\n"
        "  --method winspace|wm How the layout is switched (default winspace)\n"
        "  --no-tray            Hide the icon next to the clock, now and from now on\n"
        "  --tray               Show it again\n"
        "  --install-startup    Start with Windows, with the options given here\n"
        "  --uninstall-startup  Do not start with Windows\n"
        "  --quit               Stop the running globetrot\n"
        "  --verbose            Log Globe key events to the terminal\n"
        "  --version, --help\n");
}

static bool add_run_arg(const char *option, const char *value)
{
    size_t used = strlen(g_run_args);
    int n;

    if (strchr(value, '"') != NULL)
        return false;
    n = snprintf(g_run_args + used, sizeof(g_run_args) - used,
                 strchr(value, ' ') != NULL ? " %s \"%s\"" : " %s %s", option, value);
    return n > 0 && (size_t)n < sizeof(g_run_args) - used;
}

static bool load_config(const char *path)
{
    char standard[MAX_PATH + 32];
    char errbuf[256] = {0};
    bool given = path != NULL;

    if (!given) {
        DWORD n = GetEnvironmentVariableA("APPDATA", standard, MAX_PATH);
        if (n == 0 || n >= MAX_PATH)
            return true;
        strcat(standard, "\\globetrot.conf");
        path = standard;
    }
    if (globe_config_load_file(path, &g_cfg, !given, errbuf, sizeof(errbuf)))
        return true;
    say(SAY_ERROR, "globetrot: %s: %s\n", path, errbuf);
    return false;
}

int main(int argc, char **argv)
{
    const char *cfg_path = NULL;
    uint32_t timeout_override = 0;
    int tray = -1, startup = -1;
    bool quit = false;

    globe_config_defaults(&g_cfg);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        bool ok = true;

        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(a, "--version") == 0) {
            say(SAY_INFO, "globetrot %s\n", GT_VERSION);
            return 0;
        } else if (strcmp(a, "--verbose") == 0 || strcmp(a, "-v") == 0) {
            g_verbose = true;
        } else if (strcmp(a, "--install-startup") == 0) {
            startup = 1;
        } else if (strcmp(a, "--uninstall-startup") == 0) {
            startup = 0;
        } else if (strcmp(a, "--tray") == 0) {
            tray = 1;
        } else if (strcmp(a, "--no-tray") == 0) {
            tray = 0;
        } else if (strcmp(a, "--quit") == 0) {
            quit = true;
        } else if (strcmp(a, "--config") == 0 && v != NULL) {
            char full[MAX_PATH];
            DWORD n = GetFullPathNameA(v, sizeof(full), full, NULL);
            cfg_path = v;
            ok = n > 0 && n < sizeof(full) && add_run_arg(a, full);
            i++;
        } else if (strcmp(a, "--timeout") == 0 && v != NULL) {
            char *end = NULL;
            unsigned long ms = strtoul(v, &end, 10);
            ok = end != v && *end == '\0' && ms >= GT_MIN_TAP_TIMEOUT_MS &&
                 ms <= GT_MAX_TAP_TIMEOUT_MS && add_run_arg(a, v);
            timeout_override = (uint32_t)ms;
            i++;
        } else if (strcmp(a, "--method") == 0 && v != NULL) {
            ok = (strcmp(v, "wm") == 0 || strcmp(v, "winspace") == 0) && add_run_arg(a, v);
            g_switch_method = strcmp(v, "wm") == 0 ? GT_WIN_SWITCH_WM : GT_WIN_SWITCH_SENDINPUT;
            i++;
        } else {
            say(SAY_ERROR, "globetrot: unknown or incomplete option: %s (see --help)\n", a);
            return 2;
        }
        if (!ok) {
            say(SAY_ERROR, "globetrot: %s does not take \"%s\" (see --help)\n", a, v);
            return 2;
        }
    }

    if (tray >= 0)
        remember_icon(tray != 0);
    if (startup >= 0) {
        int rc = manage_startup(startup != 0);
        if (rc != 0)
            return rc;
    }
    if (quit)
        return quit_running();
    if (tray >= 0) {
        HWND w = FindWindowA(GT_WIN_CLASS, NULL);
        if (w != NULL && PostMessageA(w, GT_WM_SHOW_ICON, tray != 0, 0))
            return 0;
    }
    if (startup >= 0)
        return 0;

    if (!load_config(cfg_path))
        return 1;
    if (timeout_override != 0)
        g_cfg.tap_timeout_ms = timeout_override;

    HANDLE mutex = CreateMutexA(NULL, TRUE, GT_WIN_MUTEX);
    if (mutex != NULL && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        say(SAY_NOTE, "globetrot: already running\n");
        return 0;
    }

    QueryPerformanceFrequency(&g_qpc_freq);
    globe_sm_init(&g_sm, &g_cfg);

    HINSTANCE self = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = self;
    wc.hIcon         = LoadIconA(self, MAKEINTRESOURCEA(IDI_APP));
    wc.lpszClassName = GT_WIN_CLASS;
    g_msg_taskbar = RegisterWindowMessageA("TaskbarCreated");
    /* Never shown. A top-level window, because message-only ones get no broadcasts. */
    if (RegisterClassA(&wc))
        g_hwnd = CreateWindowExA(WS_EX_TOOLWINDOW, GT_WIN_CLASS, "globetrot", WS_POPUP,
                                 0, 0, 0, 0, NULL, NULL, self, NULL);
    if (!g_hwnd) {
        say(SAY_ERROR, "globetrot: could not create its window (error %lu)\n", GetLastError());
        return 1;
    }

    RAWINPUTDEVICE devs[3];
    /* 1. Apple Vendor HID Fn/Globe key (Usage Page 0x00FF, Usage 0x0003) */
    devs[0].usUsagePage = APPLE_HID_USAGE_PAGE_VENDOR;
    devs[0].usUsage     = APPLE_HID_USAGE_FN_GLOBE;
    devs[0].dwFlags     = RIDEV_INPUTSINK;
    devs[0].hwndTarget  = g_hwnd;
    /* 2. Standard keyboard (detects concurrent keys to cancel solo tap) */
    devs[1].usUsagePage = HID_USAGE_PAGE_GENERIC;
    devs[1].usUsage     = HID_USAGE_GENERIC_KEYBOARD;
    devs[1].dwFlags     = RIDEV_INPUTSINK;
    devs[1].hwndTarget  = g_hwnd;
    /* 3. Standard mouse (detects Globe+click / Globe+scroll) */
    devs[2].usUsagePage = HID_USAGE_PAGE_GENERIC;
    devs[2].usUsage     = HID_USAGE_GENERIC_MOUSE;
    devs[2].dwFlags     = RIDEV_INPUTSINK;
    devs[2].hwndTarget  = g_hwnd;

    if (!RegisterRawInputDevices(devs, 3, sizeof(RAWINPUTDEVICE))) {
        say(SAY_ERROR, "globetrot: could not listen to the keyboard (error %lu)\n", GetLastError());
        return 1;
    }

    if (g_verbose)
        say(SAY_NOTE, "globetrot: listening (timeout=%u ms, method=%s)\n",
            (unsigned)g_cfg.tap_timeout_ms,
            g_switch_method == GT_WIN_SWITCH_WM ? "wm" : "winspace");

    g_icon_wanted = !icon_hidden();
    update_icon();

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }

    if (mutex != NULL)
        CloseHandle(mutex);
    return (int)m.wParam;
}
