/*
 * SteepXP - finds the player's XP in the running game Steep and adds XP over time.
 *
 * Steep's memory layout isn't known ahead of time, so the tool finds the XP value
 * itself using the "XP left until next level" number shown on screen:
 *
 *   1  type the XP-left number you see now      -> snapshot of game memory
 *      (go earn some XP in the game: finish a challenge, discover a spot, ...)
 *   2  type the new XP-left number              -> keeps values that moved by exactly
 *                                                  the amount you gained
 *   2  repeat after earning XP again            -> until only a few matches remain
 *   F6 start / stop adding XP (default 100,000 per second)
 *   R  start over            Esc  quit
 *
 * Keys are read from this program's own console window, so they only work while
 * that window is focused (they are not global hotkeys).
 *
 * Build (64-bit Windows):
 *   zig cc -target x86_64-windows-gnu -O2 -s -o SteepXP.exe steep_xp.c
 */

#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <stdint.h>

#define MAX_BOOST       64u                     /* most addresses we will write to        */
#define MAX_CANDS       30000000u               /* abort a scan that matches more than this */
#define MAX_SNAP_BYTES  ((size_t)3 << 30)       /* snapshot at most 3 GB of game memory   */
#define CHUNK           (1u << 20)
#define TICK_MS         100

typedef struct { uintptr_t addr; double v; int dir; } Cand;   /* dir +1: grows with XP, -1: shrinks */
typedef struct { uintptr_t base; size_t size; unsigned char *buf; } Region;

/* ---- config ---- */
static char g_procName[MAX_PATH] = "Steep.exe";
static char g_keyName[32]        = "F6";
static int  g_vk                 = VK_F6;
static int  g_isFloat            = 0;           /* 0 = 32-bit integer, 1 = float */
static long g_xpPerSec           = 100000;

/* ---- target ---- */
static HANDLE g_proc;

/* ---- scan state ---- */
static Cand   *g_c;    static size_t g_nc, g_cap;
static Region *g_snap; static size_t g_nsnap;
static int     g_stage;                          /* 0 nothing, 1 snapshot taken, 2 candidates */
static long    g_prevLeft;                       /* last "XP left" number the user typed */

/* ---- boost state ---- */
static volatile LONG g_run;
static HANDLE        g_thread;
static Cand          g_b[MAX_BOOST];
static size_t        g_nb;
static int           g_boosting;

static BYTE g_down[256];

/* ------------------------------------------------------------------ */
/* config                                                              */

static int parse_key(const char *s)
{
    static const struct { const char *name; int vk; } names[] = {
        {"space", VK_SPACE}, {"tab", VK_TAB},     {"insert", VK_INSERT},
        {"delete", VK_DELETE}, {"home", VK_HOME}, {"end", VK_END},
        {"pageup", VK_PRIOR}, {"pagedown", VK_NEXT}, {"capslock", VK_CAPITAL},
    };
    if (!s || !*s) return 0;
    if ((s[0] == 'F' || s[0] == 'f') && s[1]) {
        int n = atoi(s + 1);
        if (n >= 1 && n <= 12) return VK_F1 + n - 1;
    }
    if (!s[1]) {
        int c = toupper((unsigned char)s[0]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (_stricmp(s, names[i].name) == 0) return names[i].vk;
    return 0;
}

static void config_path(char *out, size_t n)
{
    GetModuleFileNameA(NULL, out, (DWORD)n);
    char *dot = strrchr(out, '.');
    char *slash = strrchr(out, '\\');
    if (dot && (!slash || dot > slash)) *dot = 0;
    strncat(out, ".ini", n - strlen(out) - 1);
}

static void write_default_ini(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(
        "[steep]\n"
        "; Name of the game's process\n"
        "process=Steep.exe\n"
        "; Key that starts/stops the XP boost (works only while the SteepXP window is focused).\n"
        "; F1-F12, A-Z, 0-9, Space, Tab, Insert, Delete, Home, End, PageUp, PageDown\n"
        "; (1, 2, R and Esc are used by the scanner)\n"
        "hotkey=F6\n"
        "; How much XP to add per second while the boost is on\n"
        "xp_per_second=100000\n"
        "; How the game stores XP: int (default) or float. Try 'float' if the scan finds nothing.\n"
        "type=int\n", f);
    fclose(f);
}

static void load_config(const char *path)
{
    char buf[256];
    GetPrivateProfileStringA("steep", "process", "Steep.exe", g_procName, sizeof g_procName, path);

    GetPrivateProfileStringA("steep", "hotkey", "F6", buf, sizeof buf, path);
    int vk = parse_key(buf);
    if (vk && vk != '1' && vk != '2' && vk != 'R') {
        g_vk = vk;
        strncpy(g_keyName, buf, sizeof g_keyName - 1);
        g_keyName[sizeof g_keyName - 1] = 0;
    }

    long xp = GetPrivateProfileIntA("steep", "xp_per_second", 100000, path);
    if (xp > 0) g_xpPerSec = xp;

    GetPrivateProfileStringA("steep", "type", "int", buf, sizeof buf, path);
    g_isFloat = (_stricmp(buf, "float") == 0);
}

/* ------------------------------------------------------------------ */
/* process lookup                                                      */

static DWORD find_process(const char *name)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe;
    pe.dwSize = sizeof pe;
    DWORD pid = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, name) == 0 && pe.th32ProcessID != GetCurrentProcessId()) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

/* ------------------------------------------------------------------ */
/* scanning                                                            */

/* Read a 4-byte value as a plausible XP number. */
static int val_at(const unsigned char *p, double *out)
{
    if (g_isFloat) {
        float f;
        memcpy(&f, p, 4);
        if (!isfinite(f) || f < 0.0f || f > 1e9f) return 0;
        *out = (double)f;
    } else {
        int32_t n;
        memcpy(&n, p, 4);
        if (n < 0 || n > 2000000000) return 0;
        *out = (double)n;
    }
    return 1;
}

/* Did the value move by exactly dir * gained? */
static int step_matches(double oldv, double newv, double gained, int dir)
{
    double diff = (newv - oldv) - dir * gained;
    return g_isFloat ? fabs(diff) < 0.6 : diff == 0.0;
}

static int writable_region(const MEMORY_BASIC_INFORMATION *m)
{
    if (m->State != MEM_COMMIT) return 0;
    if (m->Protect & (PAGE_GUARD | PAGE_NOACCESS)) return 0;
    if (m->Type != MEM_PRIVATE && m->Type != MEM_IMAGE) return 0;
    DWORD p = m->Protect & 0xFF;
    return p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE;
}

static void snap_free(void)
{
    for (size_t i = 0; i < g_nsnap; i++) free(g_snap[i].buf);
    free(g_snap);
    g_snap = NULL;
    g_nsnap = 0;
}

static void scan_reset(void)
{
    snap_free();
    free(g_c);
    g_c = NULL;
    g_nc = g_cap = 0;
    g_stage = 0;
}

static int cand_add(uintptr_t a, double v, int dir)
{
    if (g_nc == g_cap) {
        size_t ncap = g_cap ? g_cap * 2 : (1u << 20);
        Cand *p = (Cand *)realloc(g_c, ncap * sizeof *p);
        if (!p) return 0;
        g_c = p;
        g_cap = ncap;
    }
    g_c[g_nc].addr = a;
    g_c[g_nc].v = v;
    g_c[g_nc].dir = dir;
    g_nc++;
    return 1;
}

static void report(void)
{
    printf("  %llu matching address(es)", (unsigned long long)g_nc);
    if (g_nc <= 8 && g_nc > 0) {
        printf(":");
        for (size_t i = 0; i < g_nc; i++) printf(" %.0f(%c)", g_c[i].v, g_c[i].dir > 0 ? '+' : '-');
    }
    putchar('\n');
    if (g_nc == 0)
        puts("  Nothing left. Press R and start over (or set type=float in the ini).");
    else if (g_nc <= MAX_BOOST)
        printf("  Good enough: press %s to start adding XP. Or earn more XP and press 2 to narrow further.\n", g_keyName);
    else
        puts("  Still too many. Earn some more XP in the game, then press 2 and type the new number.");
}

/* Ask the user for a number typed on the keyboard (needs normal line input for a moment). */
static int read_number(const char *prompt, long *out)
{
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD old = 0;
    char line[64];
    int ok = 0;

    GetConsoleMode(h, &old);
    SetConsoleMode(h, ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    FlushConsoleInputBuffer(h);
    printf("%s", prompt);
    fflush(stdout);
    if (fgets(line, sizeof line, stdin)) {
        char digits[64];
        size_t n = 0;
        for (const char *p = line; *p; p++)
            if (isdigit((unsigned char)*p)) digits[n++] = *p;      /* ignores commas and spaces */
        digits[n] = 0;
        if (n > 0 && n <= 9) { *out = atol(digits); ok = 1; }
    }
    SetConsoleMode(h, old);
    FlushConsoleInputBuffer(h);
    memset(g_down, 0, sizeof g_down);
    return ok;
}

/* Remember what all writable game memory looks like right now. */
static int take_snapshot(void)
{
    scan_reset();
    size_t total = 0, cap = 0;
    uintptr_t addr = 0;
    MEMORY_BASIC_INFORMATION m;

    puts("  Taking snapshot (can take a few seconds)...");
    while (VirtualQueryEx(g_proc, (LPCVOID)addr, &m, sizeof m) == sizeof m) {
        uintptr_t next = (uintptr_t)m.BaseAddress + m.RegionSize;
        if (writable_region(&m) && m.RegionSize >= 8) {
            if (total + m.RegionSize > MAX_SNAP_BYTES) {
                puts("  (hit the 3 GB snapshot limit, skipping the rest of memory)");
                break;
            }
            unsigned char *buf = (unsigned char *)malloc(m.RegionSize);
            if (!buf) { puts("  Out of memory."); break; }
            SIZE_T got = 0;
            ReadProcessMemory(g_proc, m.BaseAddress, buf, m.RegionSize, &got);
            got &= ~(SIZE_T)7;
            if (got == 0) {
                free(buf);
            } else {
                if (g_nsnap == cap) {
                    cap = cap ? cap * 2 : 256;
                    Region *r = (Region *)realloc(g_snap, cap * sizeof *r);
                    if (!r) { free(buf); break; }
                    g_snap = r;
                }
                g_snap[g_nsnap].base = (uintptr_t)m.BaseAddress;
                g_snap[g_nsnap].size = got;
                g_snap[g_nsnap].buf = buf;
                g_nsnap++;
                total += got;
            }
        }
        if (next <= addr) break;
        addr = next;
    }

    if (g_nsnap == 0) {
        puts("  Couldn't read any game memory. Try running SteepXP as administrator.");
        return 0;
    }
    g_stage = 1;
    printf("  Snapshot done (%llu MB). Now earn some XP in the game, then press 2.\n",
           (unsigned long long)(total >> 20));
    return 1;
}

/* First press of 2: every value that moved by exactly the XP you gained. */
static void scan_from_snapshot(double gained)
{
    unsigned char *live = (unsigned char *)malloc(CHUNK);
    int over = 0;
    if (!live) { puts("  Out of memory."); return; }

    puts("  Comparing...");
    g_nc = 0;
    for (size_t r = 0; r < g_nsnap && !over; r++) {
        Region *rg = &g_snap[r];
        for (size_t off = 0; off < rg->size && !over; off += CHUNK) {
            size_t len = rg->size - off;
            if (len > CHUNK) len = CHUNK;
            SIZE_T got = 0;
            ReadProcessMemory(g_proc, (LPCVOID)(rg->base + off), live, len, &got);
            got -= got % 4;
            for (size_t i = 0; i < got; i += 4) {
                const unsigned char *o = rg->buf + off + i;
                if (memcmp(o, live + i, 4) == 0) continue;
                double ov, nv;
                if (!val_at(o, &ov) || !val_at(live + i, &nv)) continue;
                int dir = step_matches(ov, nv, gained, +1) ? +1 :
                          step_matches(ov, nv, gained, -1) ? -1 : 0;
                if (!dir) continue;
                if (g_nc >= MAX_CANDS || !cand_add(rg->base + off + i, nv, dir)) { over = 1; break; }
            }
        }
    }
    free(live);
    snap_free();

    if (over) {
        puts("  Too many matches (the game was busy). Press R and try again with a bigger XP gain.");
        scan_reset();
        return;
    }
    g_stage = 2;
    report();
}

/* Later presses of 2: re-check the surviving addresses against the new gain. */
static void filter(double gained)
{
    unsigned char page[4096];
    uintptr_t pbase = (uintptr_t)-1;
    int pvalid = 0;
    size_t out = 0;

    for (size_t i = 0; i < g_nc; i++) {
        Cand c = g_c[i];
        uintptr_t pb = c.addr & ~(uintptr_t)4095;
        if (pb != pbase) {
            SIZE_T got = 0;
            pbase = pb;
            pvalid = ReadProcessMemory(g_proc, (LPCVOID)pb, page, sizeof page, &got) && got == sizeof page;
        }
        if (!pvalid) continue;
        double nv;
        if (!val_at(page + (c.addr - pb), &nv)) continue;
        if (!step_matches(c.v, nv, gained, c.dir)) continue;
        c.v = nv;
        g_c[out++] = c;
    }
    g_nc = out;
    report();
}

/* ------------------------------------------------------------------ */
/* boost                                                               */

static DWORD WINAPI boost_thread(LPVOID unused)
{
    (void)unused;
    long stepL = g_xpPerSec * TICK_MS / 1000;
    if (stepL < 1) stepL = 1;

    while (g_run) {
        for (size_t i = 0; i < g_nb; i++) {
            unsigned char b[4];
            double v;
            if (!ReadProcessMemory(g_proc, (LPCVOID)g_b[i].addr, b, 4, NULL)) continue;
            if (!val_at(b, &v)) continue;                         /* no longer looks like XP: leave it alone */

            if (g_b[i].dir > 0) v += (double)stepL;
            else if (v > (double)stepL) v -= (double)stepL;       /* "XP left" copy: count down, never below 0 */
            else continue;

            if (g_isFloat) { float f = (float)v;   WriteProcessMemory(g_proc, (LPVOID)g_b[i].addr, &f, sizeof f, NULL); }
            else           { int32_t n = (int32_t)v; WriteProcessMemory(g_proc, (LPVOID)g_b[i].addr, &n, sizeof n, NULL); }
        }
        Sleep(TICK_MS);
    }
    return 0;
}

static void do_boost(void)
{
    if (g_stage < 2 || g_nc == 0) {
        puts("  XP not found yet. Press 1, earn XP in the game, then press 2 and type the new number.");
        return;
    }
    if (g_nc > MAX_BOOST) {
        printf("  Still %llu matches, too many to write to safely. Earn more XP and press 2 again.\n",
               (unsigned long long)g_nc);
        return;
    }
    g_nb = g_nc;
    memcpy(g_b, g_c, g_nb * sizeof g_b[0]);

    g_run = 1;
    g_thread = CreateThread(NULL, 0, boost_thread, NULL, 0, NULL);
    if (!g_thread) { g_run = 0; puts("  Couldn't start the boost thread."); return; }
    g_boosting = 1;
    printf("  XP BOOST ON: +%ld per second. Press %s to stop.\n", g_xpPerSec, g_keyName);
}

static void stop_boost(void)
{
    if (!g_boosting) return;
    g_boosting = 0;
    g_run = 0;
    if (g_thread) {
        WaitForSingleObject(g_thread, 1000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
}

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    g_run = 0;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* console input                                                       */

static int is_relevant(WORD vk)
{
    return vk == g_vk || vk == '1' || vk == '2' || vk == 'R' || vk == VK_ESCAPE;
}

/* Returns the virtual-key code of a newly pressed relevant key, or 0. */
static int poll_key(DWORD ms)
{
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (WaitForSingleObject(h, ms) != WAIT_OBJECT_0) return 0;

    while (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
        INPUT_RECORD rec;
        DWORD n = 0;
        if (!ReadConsoleInputA(h, &rec, 1, &n) || n == 0) return 0;
        if (rec.EventType == FOCUS_EVENT) {
            memset(g_down, 0, sizeof g_down);
        } else if (rec.EventType == KEY_EVENT) {
            KEY_EVENT_RECORD *k = &rec.Event.KeyEvent;
            WORD vk = k->wVirtualKeyCode;
            if (vk > 255) continue;
            if (!k->bKeyDown) { g_down[vk] = 0; continue; }
            if (g_down[vk]) continue;            /* ignore auto-repeat */
            g_down[vk] = 1;
            if (is_relevant(vk)) return vk;
        }
    }
    return 0;
}

static void print_help(void)
{
    printf("Steep XP  |  boost key: %s  |  +%ld XP/sec  |  values: %s\n\n",
           g_keyName, g_xpPerSec, g_isFloat ? "float" : "int");
    puts("Finding your XP (use windowed/borderless mode so you can see this window):");
    puts("  1. Look at the \"XP left until next level\" number in the game. Press 1 here and type it.");
    puts("  2. Earn some XP in the game (finish a challenge, discover a spot, ...).");
    puts("  3. Press 2 here and type the NEW \"XP left\" number.");
    puts("  4. Repeat 2-3 until only a few matches remain (a few dozen at most).");
    printf("  Then press %s to start adding XP, and %s again to stop.\n", g_keyName, g_keyName);
    puts("  Don't level up between two numbers (the count resets). R = start over, Esc = quit.\n");
}

int main(int argc, char **argv)
{
    char ini[MAX_PATH];
    config_path(ini, sizeof ini);
    if (GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES) write_default_ini(ini);
    load_config(ini);

    if (argc > 1) {
        int vk = parse_key(argv[1]);
        if (vk && vk != '1' && vk != '2' && vk != 'R') {
            g_vk = vk;
            strncpy(g_keyName, argv[1], sizeof g_keyName - 1);
            g_keyName[sizeof g_keyName - 1] = 0;
        } else {
            printf("Can't use '%s' as the boost key, using %s.\n", argv[1], g_keyName);
        }
    }

    SetConsoleTitleA("Steep XP");

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    SetConsoleMode(hin, ENABLE_EXTENDED_FLAGS | ENABLE_PROCESSED_INPUT | ENABLE_WINDOW_INPUT);
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    print_help();

    DWORD lastFailPid = 0;
    for (;;) {
        int announced = 0;
        DWORD pid;
        while (!(pid = find_process(g_procName))) {
            if (!announced) { printf("Looking for %s... start the game.\n", g_procName); announced = 1; }
            if (poll_key(1000) == VK_ESCAPE) return 0;
        }

        g_proc = OpenProcess(PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION |
                             PROCESS_QUERY_INFORMATION | SYNCHRONIZE, FALSE, pid);
        if (!g_proc) {
            if (lastFailPid != pid) {
                printf("Found %s (PID %lu) but can't open it (error %lu). Try running SteepXP as administrator.\n",
                       g_procName, (unsigned long)pid, (unsigned long)GetLastError());
                lastFailPid = pid;
            }
            if (poll_key(3000) == VK_ESCAPE) return 0;
            continue;
        }

        printf("Found %s (PID %lu). Ready.\n", g_procName, (unsigned long)pid);
        scan_reset();

        while (WaitForSingleObject(g_proc, 0) == WAIT_TIMEOUT) {
            int k = poll_key(250);
            if (!k) continue;

            if (k == VK_ESCAPE) {
                stop_boost();
                scan_reset();
                CloseHandle(g_proc);
                return 0;
            }
            if (k == g_vk) {
                if (g_boosting) { stop_boost(); puts("  XP boost stopped."); }
                else do_boost();
                continue;
            }
            if (g_boosting) { puts("  Stop the boost first."); continue; }

            if (k == 'R') {
                scan_reset();
                puts("  Scan reset. Press 1 and type your current \"XP left\" number.");
            } else if (k == '1') {
                long left;
                if (!read_number("  Current \"XP left until next level\": ", &left)) { puts("  Didn't catch a number."); continue; }
                if (take_snapshot()) g_prevLeft = left;
            } else if (k == '2') {
                long left;
                if (g_stage == 0) { puts("  Press 1 first and type the current XP-left number."); continue; }
                if (!read_number("  NEW \"XP left until next level\": ", &left)) { puts("  Didn't catch a number."); continue; }
                long gained = g_prevLeft - left;
                if (gained == 0) { puts("  That's the same number, so no XP was gained. Earn some XP first."); continue; }
                if (gained < 0) { puts("  The number went up, which means you levelled up. Press R and start over."); continue; }
                printf("  You gained %ld XP.\n", gained);
                if (g_stage == 1) scan_from_snapshot((double)gained);
                else filter((double)gained);
                if (g_stage == 2) g_prevLeft = left;
            }
        }

        stop_boost();
        scan_reset();
        CloseHandle(g_proc);
        g_proc = NULL;
        puts("Game closed. Waiting for it to start again...");
    }
}
