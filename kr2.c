/*
  This Source Code Form is subject to the terms of the Mozilla Public
  License, v. 2.0. If a copy of the MPL was not distributed with this
  file, You can obtain one at http://mozilla.org/MPL/2.0/.

  KR2 (KeyRate 2) - Advanced Windows keyboard repeat rate controller

  Unlike the original KR (which uses FilterKeys / SPI_SETFILTERKEYS and is
  limited by what the OS actually honours), KR2 uses a global low-level
  keyboard hook (WH_KEYBOARD_LL) to suppress the OS-generated key repeats
  and a dedicated high-resolution timer thread to inject synthetic repeats
  via SendInput at the exact rate the user specifies.

  This allows repeat rates far beyond the Windows built-in maximum (~31 cps
  via Control Panel or ~30ms via FilterKeys) - in practice up to ~1000 cps.

  Architecture
  ~~~~~~~~~~~~
    Thread 1 (main)   - Installs WH_KEYBOARD_LL hook, runs Win32 message pump.
                         The hook suppresses OS repeats and tracks physical
                         key-down / key-up state.
    Thread 2 (repeat) - High-resolution timer loop.  For every key held past
                         the configured delay, emits synthetic keystrokes via
                         SendInput at the configured rate.
    Console handler   - Catches Ctrl+C (and window close) for clean shutdown.
    Stop command      - A second invocation with "stop" signals the running
                         instance via a named event.

  Build (MSYS2 UCRT64):
    mingw32-make
  Or directly:
    gcc -O2 -Wall -Wextra -pedantic -DWIN32_LEAN_AND_MEAN -s -o kr2.exe kr2.c -luser32 -lwinmm -ladvapi32

  Compatibility:
    Windows 7, 10, 11 (any edition).  No drivers or admin privileges required.
*/

#include <windows.h>
#include <mmsystem.h>   /* timeBeginPeriod / timeEndPeriod */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

/* advapi32 for Registry API (RegOpenKeyEx, RegSetValueEx, etc.) */
#include <winreg.h>

/* ── MSVC auto-link (ignored by GCC/MinGW) ───────────────────────── */
#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "advapi32.lib")
#endif

/* ── Build-time overrides ─────────────────────────────────────────── */
#ifndef KR2_VERSION
#define KR2_VERSION "0.1.0"
#endif

/* ── Configurable limits ──────────────────────────────────────────── */
#define DELAY_MIN_MS   0
#define DELAY_MAX_MS   5000
#define RATE_MIN_MS    1       /* 1 ms = 1000 keys/sec theoretical max  */
#define RATE_MAX_MS    2000

/* ── IPC names (Local\ = per-session, works without admin) ────────── */
#define MUTEX_NAME       L"Local\\KR2_Mutex_v1"
#define STOP_EVENT_NAME  L"Local\\KR2_StopEvent_v1"
#define SHMEM_NAME       L"Local\\KR2_SharedMem_v1"

/* ── Shared memory layout (published by the running instance) ─────── */
typedef struct {
    DWORD   delay_ms;
    DWORD   rate_ms;
    DWORD   pid;
} KR2SharedData;

/* ── Environment variable set by parent when spawning daemon child ─── */
#define DAEMON_ENV_VAR   "KR2_DAEMON_CHILD"
#define DAEMON_ENV_VAL   "1"

/* ── Registry auto-start ───────────────────────────────────────── */
#define STARTUP_REG_KEY   "Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define STARTUP_REG_VALUE "KR2"

/* ── Per-key tracking ─────────────────────────────────────────────── */
typedef struct {
    volatile LONG   isDown;          /* TRUE while physically held         */
    volatile LONG   isRepeating;     /* TRUE once delay has elapsed        */
    WORD            scanCode;        /* scan code captured from the hook   */
    BOOL            isExtended;      /* LLKHF_EXTENDED flag                */
    LARGE_INTEGER   downTime;        /* QPC when physical key-down arrived */
    LARGE_INTEGER   lastRepeatTime;  /* QPC of last synthetic repeat sent  */
} KeyState;

/* ── Globals ──────────────────────────────────────────────────────── */
static volatile BOOL  g_running       = TRUE;
static BOOL           g_is_daemon     = FALSE;   /* TRUE in detached child */
static DWORD          g_delay_ms      = 200;
static DWORD          g_rate_ms       = 15;

static HHOOK          g_hook          = NULL;
static HANDLE         g_stop_event    = NULL;
static HANDLE         g_mutex         = NULL;
static HANDLE         g_repeat_thread = NULL;
static HANDLE         g_shmem         = NULL;   /* named file mapping     */
static KR2SharedData *g_shared        = NULL;   /* mapped view            */
static LARGE_INTEGER  g_qpc_freq;

static KeyState       g_keys[256];   /* indexed by virtual-key code 0..255 */

/* ══════════════════════════════════════════════════════════════════════
   Helpers
   ══════════════════════════════════════════════════════════════════════ */

/*  Keys that should NEVER be auto-repeated by KR2.
    Modifier / toggle / special keys are passed through untouched.           */
static BOOL is_non_repeating_key(BYTE vk)
{
    switch (vk) {
    /* Modifiers */
    case VK_SHIFT:   case VK_LSHIFT:   case VK_RSHIFT:
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU:    case VK_LMENU:    case VK_RMENU:
    case VK_LWIN:    case VK_RWIN:
    /* Toggles */
    case VK_CAPITAL: case VK_NUMLOCK:  case VK_SCROLL:
    /* Special */
    case VK_SNAPSHOT: /* Print Screen */
    case VK_PAUSE:
    case VK_CANCEL:   /* Ctrl+Break */
        return TRUE;
    default:
        return FALSE;
    }
}

static void send_key_down(BYTE vk, WORD scan, BOOL extended)
{
    INPUT inp;
    ZeroMemory(&inp, sizeof(inp));
    inp.type           = INPUT_KEYBOARD;
    inp.ki.wVk         = vk;
    inp.ki.wScan       = scan;
    inp.ki.dwFlags     = extended ? KEYEVENTF_EXTENDEDKEY : 0;
    /* dwExtraInfo is left at 0 – the LLKHF_INJECTED flag set by SendInput
       is sufficient for the hook to recognize our own events. */
    SendInput(1, &inp, sizeof(INPUT));
}

static void print_win32_error(const char *ctx)
{
    DWORD   err = GetLastError();
    LPSTR   msg = NULL;
    FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPSTR)&msg, 0, NULL);
    if (msg) {
        fprintf(stderr, "%s (error %lu): %s", ctx, (unsigned long)err, msg);
        /* FormatMessage output includes trailing \r\n */
        LocalFree(msg);
    } else {
        fprintf(stderr, "%s (error %lu).\n", ctx, (unsigned long)err);
    }
}

/* ══════════════════════════════════════════════════════════════════════
   Low-level keyboard hook
   ══════════════════════════════════════════════════════════════════════ */

static LRESULT CALLBACK ll_keyboard_proc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode < 0)
        return CallNextHookEx(g_hook, nCode, wParam, lParam);

    const KBDLLHOOKSTRUCT *kb = (const KBDLLHOOKSTRUCT *)lParam;
    BYTE vk = (BYTE)(kb->vkCode & 0xFF);

    /* ── Pass through any injected event (our own SendInput + other software) */
    if (kb->flags & LLKHF_INJECTED)
        return CallNextHookEx(g_hook, nCode, wParam, lParam);

    /* ── Modifiers / toggles / special keys: never interfere ─────────── */
    if (is_non_repeating_key(vk))
        return CallNextHookEx(g_hook, nCode, wParam, lParam);

    /* ── Key-down ─────────────────────────────────────────────────────── */
    if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
        /*  InterlockedCompareExchange(&isDown, TRUE, FALSE):
            If the key was NOT already down (old==FALSE), atomically set it
            to TRUE and return FALSE → first physical press.
            If it WAS already down (old==TRUE), return TRUE → OS repeat. */
        if (!InterlockedCompareExchange(&g_keys[vk].isDown, TRUE, FALSE)) {
            /* First physical press – record metadata, let the event through */
            g_keys[vk].scanCode   = (WORD)kb->scanCode;
            g_keys[vk].isExtended = !!(kb->flags & LLKHF_EXTENDED);
            QueryPerformanceCounter(&g_keys[vk].downTime);
            InterlockedExchange(&g_keys[vk].isRepeating, FALSE);
            return CallNextHookEx(g_hook, nCode, wParam, lParam);
        }
        /* OS-generated repeat → suppress it; our thread handles repeats */
        return 1;
    }

    /* ── Key-up ───────────────────────────────────────────────────────── */
    if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
        InterlockedExchange(&g_keys[vk].isDown, FALSE);
        InterlockedExchange(&g_keys[vk].isRepeating, FALSE);
        return CallNextHookEx(g_hook, nCode, wParam, lParam);
    }

    return CallNextHookEx(g_hook, nCode, wParam, lParam);
}

/* ══════════════════════════════════════════════════════════════════════
   Repeat thread  (high-resolution timer loop)
   ══════════════════════════════════════════════════════════════════════ */

static DWORD WINAPI repeat_thread_proc(LPVOID param)
{
    (void)param;

    /* Pre-compute timing thresholds in QPC ticks */
    const LONGLONG delay_ticks  =
        (LONGLONG)g_delay_ms * g_qpc_freq.QuadPart / 1000;
    const LONGLONG rate_ticks   =
        (LONGLONG)g_rate_ms  * g_qpc_freq.QuadPart / 1000;

    /* Request 1 ms system timer resolution (affects Sleep granularity) */
    timeBeginPeriod(1);

    while (g_running) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);

        for (int vk = 0; vk < 256; vk++) {
            if (!g_keys[vk].isDown)
                continue;

            /* Safety: verify the physical key is actually still held.
               Catches edge cases where the hook missed a key-up event
               (e.g. after UAC dialog, lock-screen transition). */
            if (!(GetAsyncKeyState(vk) & 0x8000)) {
                InterlockedExchange(&g_keys[vk].isDown, FALSE);
                InterlockedExchange(&g_keys[vk].isRepeating, FALSE);
                continue;
            }

            const LONGLONG elapsed =
                now.QuadPart - g_keys[vk].downTime.QuadPart;

            if (!g_keys[vk].isRepeating) {
                /* Still within initial delay? */
                if (elapsed < delay_ticks)
                    continue;
                /* Delay elapsed → start repeating */
                InterlockedExchange(&g_keys[vk].isRepeating, TRUE);
                g_keys[vk].lastRepeatTime = now;
                send_key_down((BYTE)vk,
                              g_keys[vk].scanCode,
                              g_keys[vk].isExtended);
            } else {
                /* Already repeating – check rate interval */
                const LONGLONG since_last =
                    now.QuadPart - g_keys[vk].lastRepeatTime.QuadPart;
                if (since_last >= rate_ticks) {
                    g_keys[vk].lastRepeatTime = now;
                    send_key_down((BYTE)vk,
                                  g_keys[vk].scanCode,
                                  g_keys[vk].isExtended);
                }
            }
        }

        /* Sleep(1) with timeBeginPeriod(1) yields ~1 ms granularity.
           For rate_ms >= 2 this is accurate enough.  For rate_ms == 1
           there may be slight jitter but the throughput stays very high. */
        Sleep(1);
    }

    timeEndPeriod(1);
    return 0;
}

/* ══════════════════════════════════════════════════════════════════════
   Console Ctrl+C / window-close handler
   ══════════════════════════════════════════════════════════════════════ */

static BOOL WINAPI console_ctrl_handler(DWORD ctrlType)
{
    (void)ctrlType;
    g_running = FALSE;
    if (g_stop_event)
        SetEvent(g_stop_event);
    return TRUE;
}

/* ══════════════════════════════════════════════════════════════════════
   Argument parsing helpers
   ══════════════════════════════════════════════════════════════════════ */

static BOOL parse_uint32(const char *s, DWORD *out)
{
    if (!s || !*s) return FALSE;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *end != '\0' || v > 0xFFFFFFFFUL)
        return FALSE;
    *out = (DWORD)v;
    return TRUE;
}

/* ══════════════════════════════════════════════════════════════════════
   Help / version
   ══════════════════════════════════════════════════════════════════════ */

static void print_version(void)
{
    printf("kr2 %s\n", KR2_VERSION);
}

static void print_help(void)
{
    printf(
        "KR2 (KeyRate 2) - Advanced Windows keyboard repeat controller\n"
        "\n"
        "USAGE\n"
        "  kr2 <delay_ms> <rate_ms>           Run in foreground.\n"
        "  kr2 <delay_ms> <rate_ms> -d        Run as background daemon.\n"
        "  kr2 stop                            Stop a running KR2 instance.\n"
        "  kr2 status                          Show running state + auto-start.\n"
        "  kr2 startup enable <delay> <rate>   Enable auto-start at login.\n"
        "  kr2 startup disable                 Disable auto-start.\n"
        "  kr2 startup                         Show auto-start state.\n"
        "  kr2 --help                          Show this help.\n"
        "  kr2 --version                       Show version.\n"
        "\n"
        "PARAMETERS\n"
        "  delay_ms   Time (ms) before a held key starts repeating.\n"
        "  rate_ms    Time (ms) between repeats (smaller = faster).\n"
        "\n"
        "OPTIONS\n"
        "  -d, --daemon     Detach and run in background (survives terminal close).\n"
        "\n"
        "EXAMPLES\n"
        "  kr2 200 15                 Foreground with delay 200, rate 15.\n"
        "  kr2 200 15 -d              Daemon (terminal can be closed).\n"
        "  kr2 100 5 -d               Daemon: very fast (200 cps).\n"
        "  kr2 status                 Show running + auto-start info.\n"
        "  kr2 startup enable 200 15  Auto-start at login with these settings.\n"
        "  kr2 startup disable        Remove auto-start.\n"
        "  kr2 stop                   Stop a running instance.\n"
        "\n"
        "HOW IT WORKS\n"
        "  KR2 installs a global low-level keyboard hook (WH_KEYBOARD_LL)\n"
        "  to intercept key events system-wide.  Physical key presses pass\n"
        "  through normally.  OS-generated repeats are suppressed and\n"
        "  replaced with synthetic repeats via SendInput, timed by a\n"
        "  high-resolution timer (QueryPerformanceCounter + Sleep(1) with\n"
        "  timeBeginPeriod(1)).\n"
        "\n"
        "  This bypasses the Windows repeat-rate ceiling (~30 cps via the\n"
        "  Control Panel or ~30 ms via FilterKeys) and allows rates up to\n"
        "  ~1000 cps.\n"
        "\n"
        "OPERATION\n"
        "  Foreground: Press Ctrl+C to stop.\n"
        "  Daemon (-d): runs detached from the terminal.  Use 'kr2 stop'.\n"
        "  Only one instance can run at a time.\n"
        "\n"
        "LIMITS (enforced)\n"
        "  delay_ms : %d .. %d\n"
        "  rate_ms  : %d .. %d\n"
        "\n"
        "COMPATIBILITY\n"
        "  Windows 7, 10, 11 (any edition).\n"
        "  No drivers or administrator privileges required.\n"
        "\n"
        "CAVEATS\n"
        "  - Anti-cheat software may flag global keyboard hooks.\n"
        "  - Very fast rates (< 5 ms) may overwhelm some applications.\n"
        "  - Under heavy system load, timing precision may degrade.\n"
        "  - SendInput cannot target elevated (admin) windows from a\n"
        "    non-elevated process (UIPI restriction).\n",
        DELAY_MIN_MS, DELAY_MAX_MS, RATE_MIN_MS, RATE_MAX_MS
    );
}

/* ══════════════════════════════════════════════════════════════════════
   Startup (auto-start) registry helpers
   ══════════════════════════════════════════════════════════════════════ */

/*  Enable auto-start: writes "<exe_path>" <delay> <rate> --daemon
    to HKCU\...\Run.  Uses --daemon so the process self-detaches at login
    (the briefly-spawned parent exits immediately, the child runs headless). */
static BOOL startup_enable(DWORD delay_ms, DWORD rate_ms)
{
    char exe_path[MAX_PATH];
    if (!GetModuleFileNameA(NULL, exe_path, MAX_PATH)) {
        print_win32_error("GetModuleFileName");
        return FALSE;
    }

    char value[MAX_PATH + 64];
    int n = snprintf(value, sizeof(value),
                     "\"%s\" %u %u --daemon", exe_path,
                     (unsigned)delay_ms, (unsigned)rate_ms);
    if (n < 0 || (size_t)n >= sizeof(value)) {
        fprintf(stderr, "Path too long for startup command.\n");
        return FALSE;
    }

    HKEY hKey = NULL;
    LONG rc = RegOpenKeyExA(HKEY_CURRENT_USER, STARTUP_REG_KEY,
                            0, KEY_SET_VALUE, &hKey);
    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "RegOpenKeyEx failed (error %ld).\n", rc);
        return FALSE;
    }

    rc = RegSetValueExA(hKey, STARTUP_REG_VALUE, 0, REG_SZ,
                        (const BYTE *)value, (DWORD)(strlen(value) + 1));
    RegCloseKey(hKey);

    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "RegSetValueEx failed (error %ld).\n", rc);
        return FALSE;
    }
    return TRUE;
}

/*  Disable auto-start: delete the KR2 value from HKCU\...\Run. */
static BOOL startup_disable(void)
{
    HKEY hKey = NULL;
    LONG rc = RegOpenKeyExA(HKEY_CURRENT_USER, STARTUP_REG_KEY,
                            0, KEY_SET_VALUE, &hKey);
    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "RegOpenKeyEx failed (error %ld).\n", rc);
        return FALSE;
    }

    rc = RegDeleteValueA(hKey, STARTUP_REG_VALUE);
    RegCloseKey(hKey);

    if (rc == ERROR_FILE_NOT_FOUND) {
        /* Value didn't exist – that's fine, already disabled */
        return TRUE;
    }
    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "RegDeleteValue failed (error %ld).\n", rc);
        return FALSE;
    }
    return TRUE;
}

/*  Query auto-start: read the KR2 value from HKCU\...\Run.
    Returns TRUE if the value exists.  If buf/bufsz are provided,
    copies the command string into buf. */
static BOOL startup_query(char *buf, size_t bufsz)
{
    HKEY hKey = NULL;
    LONG rc = RegOpenKeyExA(HKEY_CURRENT_USER, STARTUP_REG_KEY,
                            0, KEY_QUERY_VALUE, &hKey);
    if (rc != ERROR_SUCCESS)
        return FALSE;

    DWORD type = 0;
    DWORD cb   = (buf && bufsz > 0) ? (DWORD)(bufsz - 1) : 0;
    BYTE *data = (buf && bufsz > 0) ? (BYTE *)buf : NULL;

    rc = RegQueryValueExA(hKey, STARTUP_REG_VALUE, NULL, &type,
                          data, data ? &cb : NULL);
    RegCloseKey(hKey);

    if (rc != ERROR_SUCCESS || type != REG_SZ)
        return FALSE;

    if (buf && bufsz > 0)
        buf[cb] = '\0';  /* ensure null-termination */

    return TRUE;
}

/* ══════════════════════════════════════════════════════════════════════
   Daemon: re-launch self as detached process
   ══════════════════════════════════════════════════════════════════════ */

/*  Builds a command line from the original argv, stripping -d/--daemon
    (the child detects it is a daemon via the environment variable). */
static BOOL spawn_daemon(int argc, char **argv)
{
    /* Set env var so the child knows it is the daemon */
    if (!SetEnvironmentVariableA(DAEMON_ENV_VAR, DAEMON_ENV_VAL)) {
        print_win32_error("SetEnvironmentVariable");
        return FALSE;
    }

    /* Build command line, skipping -d / --daemon */
    char cmdline[4096];
    size_t pos = 0;

    /* Use the full path of the current executable */
    char exe_path[MAX_PATH];
    if (!GetModuleFileNameA(NULL, exe_path, MAX_PATH)) {
        print_win32_error("GetModuleFileName");
        return FALSE;
    }

    /* Quote the executable path */
    int n = snprintf(cmdline + pos, sizeof(cmdline) - pos, "\"%s\"", exe_path);
    if (n < 0 || (size_t)n >= sizeof(cmdline) - pos) return FALSE;
    pos += (size_t)n;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--daemon") == 0)
            continue;
        n = snprintf(cmdline + pos, sizeof(cmdline) - pos, " %s", argv[i]);
        if (n < 0 || (size_t)n >= sizeof(cmdline) - pos) return FALSE;
        pos += (size_t)n;
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    /*  DETACHED_PROCESS        → no console at all (survives terminal close)
        CREATE_NEW_PROCESS_GROUP → Ctrl+C in parent won't reach the child  */
    BOOL ok = CreateProcessA(
        exe_path,
        cmdline,
        NULL, NULL,
        FALSE,              /* don't inherit handles */
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
        NULL,               /* inherit env (includes KR2_DAEMON_CHILD=1) */
        NULL,               /* inherit cwd */
        &si, &pi);

    if (!ok) {
        print_win32_error("CreateProcess (daemon)");
        return FALSE;
    }

    /* We don't need the handles; the child runs independently */
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    /* Clean up the env var in this (parent) process */
    SetEnvironmentVariableA(DAEMON_ENV_VAR, NULL);

    return TRUE;
}

/* ══════════════════════════════════════════════════════════════════════
   Cleanup
   ══════════════════════════════════════════════════════════════════════ */

static void cleanup(void)
{
    g_running = FALSE;

    if (g_repeat_thread) {
        WaitForSingleObject(g_repeat_thread, 3000);
        CloseHandle(g_repeat_thread);
        g_repeat_thread = NULL;
    }
    if (g_hook) {
        UnhookWindowsHookEx(g_hook);
        g_hook = NULL;
    }
    if (g_shared) {
        UnmapViewOfFile(g_shared);
        g_shared = NULL;
    }
    if (g_shmem) {
        CloseHandle(g_shmem);
        g_shmem = NULL;
    }
    if (g_stop_event) {
        CloseHandle(g_stop_event);
        g_stop_event = NULL;
    }
    if (g_mutex) {
        ReleaseMutex(g_mutex);
        CloseHandle(g_mutex);
        g_mutex = NULL;
    }
}

/* ══════════════════════════════════════════════════════════════════════
   Entry point
   ══════════════════════════════════════════════════════════════════════ */

int main(int argc, char **argv)
{
    /* ── Detect if we are the daemon child ────────────────────────── */
    {
        char env_buf[8] = {0};
        if (GetEnvironmentVariableA(DAEMON_ENV_VAR, env_buf, sizeof(env_buf)) > 0
            && strcmp(env_buf, DAEMON_ENV_VAL) == 0)
        {
            g_is_daemon = TRUE;
            /* Clear the variable so grandchildren don't inherit it */
            SetEnvironmentVariableA(DAEMON_ENV_VAR, NULL);
        }
    }

    /* ── No arguments → show help ────────────────────────────────── */
    if (argc == 1) {
        print_help();
        return 2;
    }

    /* ── Scan for --help / --version first ───────────────────────── */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help();
            return 0;
        }
        if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        }
    }

    /* ── "stop" command: signal a running instance to exit ────────── */
    if (strcmp(argv[1], "stop") == 0) {
        HANDLE evt = OpenEventW(EVENT_MODIFY_STATE, FALSE, STOP_EVENT_NAME);
        if (!evt) {
            fprintf(stderr, "No running KR2 instance found.\n");
            return 1;
        }
        SetEvent(evt);
        CloseHandle(evt);
        printf("Stop signal sent to running KR2 instance.\n");
        return 0;
    }

    /* ── "status" command: check if an instance is running ────────── */
    if (strcmp(argv[1], "status") == 0) {
        BOOL is_running = FALSE;
        HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, MUTEX_NAME);
        if (!m) {
            printf("KR2 is not running.\n");
        } else {
            is_running = TRUE;
            CloseHandle(m);

            /* Try to read shared parameters */
            HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, SHMEM_NAME);
            if (hMap) {
                const KR2SharedData *sd = (const KR2SharedData *)
                    MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(KR2SharedData));
                if (sd) {
                    printf("KR2 is running (pid=%lu): delay=%u ms, rate=%u ms (~%u cps).\n",
                           (unsigned long)sd->pid,
                           (unsigned)sd->delay_ms,
                           (unsigned)sd->rate_ms,
                           sd->rate_ms > 0 ? (unsigned)(1000 / sd->rate_ms) : 0);
                    UnmapViewOfFile(sd);
                } else {
                    printf("KR2 is running.\n");
                }
                CloseHandle(hMap);
            } else {
                printf("KR2 is running.\n");
            }
        }

        /* Show auto-start state */
        char startup_cmd[512];
        if (startup_query(startup_cmd, sizeof(startup_cmd)))
            printf("Auto-start: enabled (%s).\n", startup_cmd);
        else
            printf("Auto-start: disabled.\n");

        return is_running ? 0 : 1;
    }

    /* ── "startup" subcommand: manage auto-start ─────────────────── */
    if (strcmp(argv[1], "startup") == 0) {
        /* kr2 startup  (no args → show current state) */
        if (argc == 2) {
            char startup_cmd[512];
            if (startup_query(startup_cmd, sizeof(startup_cmd)))
                printf("Auto-start: enabled (%s).\n", startup_cmd);
            else
                printf("Auto-start: disabled.\n");
            return 0;
        }

        /* kr2 startup disable */
        if (strcmp(argv[2], "disable") == 0) {
            if (!startup_disable())
                return 1;
            printf("Auto-start disabled (removed from registry).\n");
            return 0;
        }

        /* kr2 startup enable <delay_ms> <rate_ms> */
        if (strcmp(argv[2], "enable") == 0) {
            if (argc < 5) {
                fprintf(stderr, "Usage: kr2 startup enable <delay_ms> <rate_ms>\n");
                return 2;
            }
            DWORD d = 0, r = 0;
            if (!parse_uint32(argv[3], &d) || !parse_uint32(argv[4], &r)) {
                fprintf(stderr, "Invalid numeric arguments.\n");
                return 2;
            }
            if (d > DELAY_MAX_MS) {
                fprintf(stderr, "delay_ms out of range (%d..%d).\n",
                        DELAY_MIN_MS, DELAY_MAX_MS);
                return 2;
            }
            if (r < RATE_MIN_MS || r > RATE_MAX_MS) {
                fprintf(stderr, "rate_ms out of range (%d..%d).\n",
                        RATE_MIN_MS, RATE_MAX_MS);
                return 2;
            }
            if (!startup_enable(d, r))
                return 1;
            printf("Auto-start enabled: delay=%u ms, rate=%u ms (~%u cps).\n",
                   (unsigned)d, (unsigned)r,
                   r > 0 ? (unsigned)(1000 / r) : 0);
            return 0;
        }

        fprintf(stderr, "Unknown startup subcommand: %s\n"
                        "Usage: kr2 startup [enable <delay_ms> <rate_ms> | disable]\n",
                argv[2]);
        return 2;
    }

    /* ── Scan for -d/--daemon flag ────────────────────────────────── */
    BOOL want_daemon = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--daemon") == 0)
            want_daemon = TRUE;
    }

    /* ── Parse <delay_ms> <rate_ms> (first two non-flag args) ────── */
    const char *arg_delay = NULL, *arg_rate = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') continue;   /* skip flags */
        if      (!arg_delay) arg_delay = argv[i];
        else if (!arg_rate)  arg_rate  = argv[i];
    }

    if (!arg_delay || !arg_rate) {
        fprintf(stderr, "Expected: kr2 <delay_ms> <rate_ms> [-d]\n"
                        "Use --help for usage.\n");
        return 2;
    }

    if (!parse_uint32(arg_delay, &g_delay_ms) ||
        !parse_uint32(arg_rate,  &g_rate_ms))
    {
        fprintf(stderr, "Invalid numeric arguments.\n");
        return 2;
    }

    if (g_delay_ms > DELAY_MAX_MS) {
        fprintf(stderr, "delay_ms out of range (%d..%d).\n",
                DELAY_MIN_MS, DELAY_MAX_MS);
        return 2;
    }
    if (g_rate_ms < RATE_MIN_MS || g_rate_ms > RATE_MAX_MS) {
        fprintf(stderr, "rate_ms out of range (%d..%d).\n",
                RATE_MIN_MS, RATE_MAX_MS);
        return 2;
    }

    /* ── Daemon fork: re-launch self as detached process ──────────── */
    if (want_daemon && !g_is_daemon) {
        if (!spawn_daemon(argc, argv))
            return 1;
        printf("KR2 daemon started: delay=%u ms, rate=%u ms (~%u cps).\n"
               "Use 'kr2 stop' to stop it.\n",
               (unsigned)g_delay_ms, (unsigned)g_rate_ms,
               g_rate_ms > 0 ? (unsigned)(1000 / g_rate_ms) : 0);
        return 0;
    }

    /* ── Single-instance enforcement ─────────────────────────────── */
    g_mutex = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (!g_mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        fprintf(stderr,
            "Another KR2 instance is already running.\n"
            "Use 'kr2 stop' to stop it first.\n");
        if (g_mutex) CloseHandle(g_mutex);
        return 1;
    }

    /* ── Create named stop event (for remote "kr2 stop" command) ─── */
    g_stop_event = CreateEventW(NULL, TRUE, FALSE, STOP_EVENT_NAME);
    if (!g_stop_event) {
        print_win32_error("CreateEvent");
        ReleaseMutex(g_mutex); CloseHandle(g_mutex);
        return 1;
    }

    /* ── Initialize timing ───────────────────────────────────────── */
    if (!QueryPerformanceFrequency(&g_qpc_freq) ||
        g_qpc_freq.QuadPart == 0)
    {
        fprintf(stderr, "High-resolution performance counter not available.\n");
        cleanup();
        return 1;
    }

    /* ── Publish parameters via shared memory ────────────────────── */
    g_shmem = CreateFileMappingW(
        INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
        0, sizeof(KR2SharedData), SHMEM_NAME);
    if (g_shmem) {
        g_shared = (KR2SharedData *)
            MapViewOfFile(g_shmem, FILE_MAP_WRITE, 0, 0, sizeof(KR2SharedData));
        if (g_shared) {
            g_shared->delay_ms = g_delay_ms;
            g_shared->rate_ms  = g_rate_ms;
            g_shared->pid      = GetCurrentProcessId();
        }
    }

    ZeroMemory(g_keys, sizeof(g_keys));
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    if (!g_is_daemon) {
        printf("KR2: delay=%u ms, rate=%u ms (~%u cps). "
               "Press Ctrl+C or run 'kr2 stop' to exit.\n",
               (unsigned)g_delay_ms, (unsigned)g_rate_ms,
               g_rate_ms > 0 ? (unsigned)(1000 / g_rate_ms) : 0);
    }

    /* ── Install low-level keyboard hook ─────────────────────────── */
    g_hook = SetWindowsHookExA(WH_KEYBOARD_LL, ll_keyboard_proc,
                               GetModuleHandle(NULL), 0);
    if (!g_hook) {
        print_win32_error("SetWindowsHookEx(WH_KEYBOARD_LL)");
        cleanup();
        return 1;
    }

    /* ── Start the repeat-injection thread ───────────────────────── */
    g_repeat_thread = CreateThread(NULL, 0, repeat_thread_proc, NULL, 0, NULL);
    if (!g_repeat_thread) {
        print_win32_error("CreateThread (repeat)");
        cleanup();
        return 1;
    }

    /* ── Win32 message loop (REQUIRED for WH_KEYBOARD_LL to work) ── */
    MSG msg;
    while (g_running) {
        /* Wait for either the stop event or a window message.
           Timeout every 500 ms so we can re-check g_running. */
        DWORD wait = MsgWaitForMultipleObjects(
            1, &g_stop_event,
            FALSE,       /* return when ANY object is signalled */
            500,         /* timeout so we periodically re-check */
            QS_ALLINPUT);

        if (wait == WAIT_OBJECT_0) {
            /* Stop event was signalled */
            g_running = FALSE;
            break;
        }

        /* Drain queued messages (hook callbacks arrive as messages) */
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = FALSE;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }

    /* ── Clean up and exit ───────────────────────────────────────── */
    cleanup();
    if (!g_is_daemon)
        printf("\nKR2: Stopped.\n");
    return 0;
}
