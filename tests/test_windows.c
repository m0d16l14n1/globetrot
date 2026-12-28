/* SPDX-License-Identifier: MIT
 * Checks the windowed globetrot.exe from outside, in Windows or Wine:
 *
 *   globetrot-test.exe path\to\globetrot.exe
 *
 * It stops a running globetrot, and puts the user's Run entry and settings back at the end. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../win/resource.h"
#include "win_version.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define CLASS   "GlobetrotHiddenWindow"
#define RUN_KEY "Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define OFF_KEY "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define SETTINGS "Software\\globetrot"

static char g_exe[MAX_PATH];
static char g_out[4096];
static int g_bad, g_good;

static void check(const char *what, bool ok)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (ok)
        g_good++;
    else
        g_bad++;
}

/* Runs globetrot with ARGS; wait: up to 10 s for its end, with the output in g_out. Returns the exit
 * code, -1 when it did not end, -2 when it did not start. keep: leave it running, hand out its handle. */
static long run(const char *args, HANDLE *keep)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    STARTUPINFOA si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi;
    char line[2 * MAX_PATH], file[MAX_PATH];
    HANDLE out = INVALID_HANDLE_VALUE;
    DWORD code = 0, got = 0;
    long rc;

    g_out[0] = '\0';
    snprintf(line, sizeof(line), "\"%s\" %s", g_exe, args);
    if (keep == NULL) {
        GetTempPathA(sizeof(file) - 32, file);
        strcat(file, "globetrot-test.txt");
        out = CreateFileA(file, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
    }
    if (!CreateProcessA(NULL, line, NULL, NULL, keep == NULL, 0, NULL, NULL, &si, &pi)) {
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        return -2;
    }
    CloseHandle(pi.hThread);
    if (keep != NULL) {
        *keep = pi.hProcess;
        return 0;
    }
    rc = WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0 &&
         GetExitCodeProcess(pi.hProcess, &code) ? (long)code : -1;
    if (rc == -1)
        TerminateProcess(pi.hProcess, 99);
    CloseHandle(pi.hProcess);
    SetFilePointer(out, 0, NULL, FILE_BEGIN);
    if (ReadFile(out, g_out, sizeof(g_out) - 1, &got, NULL))
        g_out[got] = '\0';
    CloseHandle(out);
    return rc;
}

static HWND window(void)
{
    for (int i = 0; i < 50; i++) {
        HWND w = FindWindowA(CLASS, NULL);
        if (w != NULL)
            return w;
        Sleep(100);
    }
    return NULL;
}

/* The program handles its messages in order: when this returns, it has seen all earlier ones. */
static bool settled(HWND w)
{
    DWORD_PTR r;
    return SendMessageTimeoutA(w, WM_NULL, 0, 0, SMTO_BLOCK, 5000, &r) != 0;
}

static bool command(HWND w, int id)
{
    DWORD_PTR r;
    return SendMessageTimeoutA(w, WM_COMMAND, id, 0, SMTO_BLOCK, 5000, &r) != 0;
}

struct value {
    HKEY root;
    const char *key, *name;
    DWORD type, size;
    BYTE data[1024];
    bool there;
};
static struct value g_saved[] = {
    { HKEY_CURRENT_USER, RUN_KEY, "globetrot", 0, 0, {0}, false },
    { HKEY_CURRENT_USER, OFF_KEY, "globetrot", 0, 0, {0}, false },
    { HKEY_CURRENT_USER, SETTINGS, "HideIcon", 0, 0, {0}, false },
};

static void keep_values(void)
{
    for (size_t i = 0; i < sizeof(g_saved) / sizeof(g_saved[0]); i++) {
        struct value *v = &g_saved[i];
        v->size = sizeof(v->data);
        v->there = RegGetValueA(v->root, v->key, v->name, RRF_RT_ANY | RRF_NOEXPAND, &v->type, v->data,
                                &v->size) == ERROR_SUCCESS;
        RegDeleteKeyValueA(v->root, v->key, v->name);
    }
}

static void put_values_back(void)
{
    for (size_t i = 0; i < sizeof(g_saved) / sizeof(g_saved[0]); i++) {
        const struct value *v = &g_saved[i];
        if (v->there)
            RegSetKeyValueA(v->root, v->key, v->name, v->type, v->data, v->size);
        else
            RegDeleteKeyValueA(v->root, v->key, v->name);
    }
}

static const char *run_entry(void)
{
    static char text[1024];
    DWORD size = sizeof(text);
    if (RegGetValueA(HKEY_CURRENT_USER, RUN_KEY, "globetrot", RRF_RT_REG_SZ, NULL, text, &size) !=
        ERROR_SUCCESS)
        text[0] = '\0';
    return text;
}

static int hide_icon(void)
{
    DWORD v = 0, size = sizeof(v);
    if (RegGetValueA(HKEY_CURRENT_USER, SETTINGS, "HideIcon", RRF_RT_REG_DWORD, NULL, &v, &size) !=
        ERROR_SUCCESS)
        return -1;
    return (int)v;
}

static WORD subsystem(void)
{
    BYTE head[4096];
    DWORD got = 0;
    HANDLE f = CreateFileA(g_exe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    const IMAGE_NT_HEADERS64 *nt;

    if (f == INVALID_HANDLE_VALUE)
        return 0;
    ReadFile(f, head, sizeof(head), &got, NULL);
    CloseHandle(f);
    if (got < sizeof(IMAGE_DOS_HEADER) ||
        (size_t)((IMAGE_DOS_HEADER *)head)->e_lfanew + sizeof(*nt) > got)
        return 0;
    nt = (const IMAGE_NT_HEADERS64 *)(head + ((IMAGE_DOS_HEADER *)head)->e_lfanew);
    return nt->OptionalHeader.Subsystem;
}

int main(int argc, char **argv)
{
    char quoted[MAX_PATH + 64];
    HANDLE proc = NULL;
    HWND w;
    long rc;
    BYTE off[12] = { 3 };

    if (argc != 2 || GetFullPathNameA(argv[1], sizeof(g_exe), g_exe, NULL) == 0) {
        fprintf(stderr, "usage: globetrot-test path\\to\\globetrot.exe\n");
        return 2;
    }
    keep_values();

    check("is a windowed program", subsystem() == IMAGE_SUBSYSTEM_WINDOWS_GUI);
    check("--quit without a running globetrot is fine", run("--quit", NULL) == 0);
    check("--version prints to a redirected output",
          run("--version", NULL) == 0 && strstr(g_out, "globetrot " GT_VERSION) != NULL);
    check("--help prints to a redirected output",
          run("--help", NULL) == 0 && strstr(g_out, "--no-tray") != NULL);
    check("an unknown option is refused",
          run("--nonsense", NULL) == 2 && strstr(g_out, "--nonsense") != NULL);
    check("an option without its value is refused", run("--timeout", NULL) == 2);
    check("a bad timeout is refused", run("--timeout 5", NULL) == 2 && strstr(g_out, "\"5\"") != NULL);
    check("a bad method is refused", run("--method both", NULL) == 2);
    check("a missing settings file is an error",
          run("--config Z:\\none\\at\\all.conf", NULL) == 1 && strstr(g_out, "all.conf") != NULL);

    check("starts", run("", &proc) == 0);
    w = window();
    check("has its window", w != NULL);
    check("the window is not shown", w != NULL && !IsWindowVisible(w));
    {
        char title[512] = "";
        DWORD pid = 0;
        bool own = false;

        GetWindowThreadProcessId(w, &pid);
        /* A program with a terminal of its own could be joined; one without it cannot. */
        GetConsoleTitleA(title, sizeof(title));
        FreeConsole();
        own = AttachConsole(pid) != 0;
        if (own)
            FreeConsole();
        AttachConsole(ATTACH_PARENT_PROCESS);
        check("has no terminal", !own);
    }

    rc = run("", NULL);
    check("a second start ends by itself", rc == 0 && strstr(g_out, "already running") != NULL);
    check("the first one stays", WaitForSingleObject(proc, 0) == WAIT_TIMEOUT && FindWindowA(CLASS, NULL) == w);

    snprintf(quoted, sizeof(quoted), "\"%s\"", g_exe);
    check("--install-startup", run("--install-startup", NULL) == 0 && strcmp(run_entry(), quoted) == 0);
    snprintf(quoted, sizeof(quoted), "\"%s\" --timeout 300 --method wm", g_exe);
    check("--install-startup keeps the other options",
          run("--install-startup --timeout 300 --method wm", NULL) == 0 && strcmp(run_entry(), quoted) == 0);
    check("menu: start with Windows off", command(w, IDM_STARTUP) && run_entry()[0] == '\0');
    snprintf(quoted, sizeof(quoted), "\"%s\"", g_exe);
    check("menu: start with Windows on", command(w, IDM_STARTUP) && strcmp(run_entry(), quoted) == 0);
    RegSetKeyValueA(HKEY_CURRENT_USER, OFF_KEY, "globetrot", REG_BINARY, off, sizeof(off));
    check("switched off in Settings: the menu switches it on again",
          command(w, IDM_STARTUP) && strcmp(run_entry(), quoted) == 0 &&
          RegGetValueA(HKEY_CURRENT_USER, OFF_KEY, "globetrot", RRF_RT_ANY, NULL, NULL, NULL) != ERROR_SUCCESS);
    check("--uninstall-startup", run("--uninstall-startup", NULL) == 0 && run_entry()[0] == '\0');
    check("--uninstall-startup twice is fine", run("--uninstall-startup", NULL) == 0);

    check("menu: hide the icon is remembered", command(w, IDM_HIDE) && hide_icon() == 1);
    check("--tray brings it back in the running one",
          run("--tray", NULL) == 0 && hide_icon() == 0 && settled(w) && FindWindowA(CLASS, NULL) == w);
    check("--no-tray", run("--no-tray", NULL) == 0 && hide_icon() == 1 && settled(w));
    check("menu: off and on", command(w, IDM_ENABLED) && command(w, IDM_ENABLED) && settled(w));
    PostMessageA(w, RegisterWindowMessageA("TaskbarCreated"), 0, 0);
    PostMessageA(w, WM_SETTINGCHANGE, 0, 0);
    check("survives a new taskbar and new settings", settled(w));

    check("--quit", run("--quit", NULL) == 0);
    rc = 99;
    if (WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) {
        DWORD code = 99;
        GetExitCodeProcess(proc, &code);
        rc = (long)code;
    }
    check("the program has ended with code 0", rc == 0 && FindWindowA(CLASS, NULL) == NULL);

    check("starts again without an icon", run("--method wm", &proc) == 0 && (w = window()) != NULL && settled(w));
    check("menu: quit", command(w, IDM_QUIT) && WaitForSingleObject(proc, 5000) == WAIT_OBJECT_0);

    put_values_back();
    printf("== %d passed, %d failed\n", g_good, g_bad);
    return g_bad != 0;
}
