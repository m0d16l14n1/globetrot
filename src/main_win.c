/* SPDX-License-Identifier: MIT
 * Windows backend for globetrot: tap Globe/Fn alone to switch keyboard layout,
 * hold Globe/Fn with another key for normal Fn behaviour.
 *
 * Uses the same deterministic state machine (globe_sm.c) as Linux.
 * Receives Apple MTP / Magic Keyboard Vendor HID reports (Usage Page 0x00FF,
 * Usage 0x0003) and standard keyboard/mouse Raw Input via RIDEV_INPUTSINK.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <hidusage.h>
#include <hidsdi.h>
#include <hidpi.h>

/* imm.h defines MOD_ALT/MOD_SHIFT macros that collide with keycodes.h enums. */
#undef MOD_ALT
#undef MOD_SHIFT

#include "globe_config.h"
#include "globe_sm.h"
#include "keycodes.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GT_WIN_TIMER_ID 1u
#define GT_WIN_CLASS    "GlobetrotHiddenWindow"
#define GT_RUN_KEY      "Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define GT_RUN_VALUE    "globetrot"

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
    for (size_t i = 0; i < out->count; i++) {
        const globe_out_event_t *ev = &out->events[i];
        switch (ev->type) {
        case GLOBE_OUT_IPC_TAP:
        case GLOBE_OUT_IPC_DOUBLE_TAP:
            if (g_verbose) {
                fprintf(stderr, "globetrot-win: %s (mode=%d, %u ms)\n",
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
                fprintf(stderr, "globetrot-win: held past timeout (%u ms)\n",
                        (unsigned)ev->elapsed_ms);
            break;
        case GLOBE_OUT_IPC_CANCELLED:
            if (g_verbose)
                fprintf(stderr, "globetrot-win: tap cancelled\n");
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
        fprintf(stderr, "globetrot-win: Fn/Globe %s\n", down ? "DOWN" : "UP");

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

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT) {
        UINT size = 0;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER)) != 0 ||
            size == 0)
            return 0;

        BYTE stack_buf[512];
        BYTE *buf = (size <= sizeof(stack_buf)) ? stack_buf : (BYTE *)malloc(size);
        if (!buf)
            return 0;

        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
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
        return 0;
    }

    if (msg == WM_TIMER && wp == GT_WIN_TIMER_ID) {
        update_timer(now_ns());
        return 0;
    }

    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcA(hwnd, msg, wp, lp);
}

static int manage_startup(bool install)
{
    HKEY key = NULL;
    LONG rc = RegOpenKeyExA(HKEY_CURRENT_USER, GT_RUN_KEY, 0, KEY_SET_VALUE, &key);
    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "globetrot: failed to open Run key (rc=%ld)\n", rc);
        return 1;
    }
    if (install) {
        char exe[MAX_PATH];
        char val[MAX_PATH + 8];
        DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
        if (len == 0 || len >= sizeof(exe)) {
            RegCloseKey(key);
            return 1;
        }
        snprintf(val, sizeof(val), "\"%s\"", exe);
        rc = RegSetValueExA(key, GT_RUN_VALUE, 0, REG_SZ,
                            (const BYTE *)val, (DWORD)(strlen(val) + 1));
        RegCloseKey(key);
        if (rc != ERROR_SUCCESS) {
            fprintf(stderr, "globetrot: failed to write Run value (rc=%ld)\n", rc);
            return 1;
        }
        printf("globetrot: installed auto-start (%s)\n", val);
        return 0;
    }
    rc = RegDeleteValueA(key, GT_RUN_VALUE);
    RegCloseKey(key);
    printf("globetrot: removed auto-start (rc=%ld)\n", rc);
    return 0;
}

static void print_usage(void)
{
    printf("Usage: globetrot [options]\n"
           "  --config <path>      Load globetrot.conf INI file\n"
           "  --timeout <ms>       Solo-tap ceiling in ms (default 400)\n"
           "  --method winspace|wm Layout switch method (default winspace)\n"
           "  --install-startup    Register in HKCU\\...\\Run\n"
           "  --uninstall-startup  Remove from HKCU\\...\\Run\n"
           "  --verbose            Log Fn/Globe events to stderr\n"
           "  --help               Show this message\n");
}

int main(int argc, char **argv)
{
    globe_config_t cfg;
    const char *cfg_path = NULL;
    uint32_t timeout_override = 0;

    globe_config_defaults(&cfg);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            g_verbose = true;
        } else if (strcmp(argv[i], "--install-startup") == 0) {
            return manage_startup(true);
        } else if (strcmp(argv[i], "--uninstall-startup") == 0) {
            return manage_startup(false);
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_override = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--method") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "wm") == 0)
                g_switch_method = GT_WIN_SWITCH_WM;
            else
                g_switch_method = GT_WIN_SWITCH_SENDINPUT;
        } else {
            fprintf(stderr, "globetrot: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    if (cfg_path != NULL) {
        char errbuf[256] = {0};
        if (!globe_config_load_file(cfg_path, &cfg, false, errbuf, sizeof(errbuf))) {
            fprintf(stderr, "globetrot: config error: %s\n", errbuf);
            return 1;
        }
    }
    if (timeout_override >= GT_MIN_TAP_TIMEOUT_MS && timeout_override <= GT_MAX_TAP_TIMEOUT_MS)
        cfg.tap_timeout_ms = timeout_override;

    HANDLE mutex = CreateMutexA(NULL, TRUE, "Local\\GlobetrotSingletonMutex");
    if (mutex != NULL && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        fprintf(stderr, "globetrot: already running\n");
        return 0;
    }

    QueryPerformanceFrequency(&g_qpc_freq);
    globe_sm_init(&g_sm, &cfg);

    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = GT_WIN_CLASS;
    if (!RegisterClassA(&wc)) {
        fprintf(stderr, "globetrot: RegisterClass failed (%lu)\n", GetLastError());
        return 1;
    }

    g_hwnd = CreateWindowExA(0, GT_WIN_CLASS, "globetrot", 0,
                             0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    if (!g_hwnd) {
        fprintf(stderr, "globetrot: CreateWindowEx failed (%lu)\n", GetLastError());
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
        fprintf(stderr, "globetrot: RegisterRawInputDevices failed (%lu)\n", GetLastError());
        return 1;
    }

    if (g_verbose)
        fprintf(stderr, "globetrot-win: listening (timeout=%u ms, method=%s)\n",
                (unsigned)cfg.tap_timeout_ms,
                g_switch_method == GT_WIN_SWITCH_WM ? "wm" : "winspace");

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }

    if (mutex != NULL)
        CloseHandle(mutex);
    return 0;
}
