// Windows shortcut hooks: Hyperkey, opt-in Alt+Tab switcher, and opt-in solo Windows-key summon.
//
// One WH_KEYBOARD_LL hook serves all three (plus Summon Hotkey recorder solo-Win capture) and
// exists only while at least one is on:
// - Hyperkey turns Caps Lock (or Right Ctrl / Right Alt) into Ctrl+Alt+Win (optionally +Shift).
//   Its own key is swallowed; pressing it injects the missing modifiers so the chord
//   reaches the focused app, and releasing the Hyper key lifts them again. A quick tap can send
//   Escape or toggle Caps Lock. Nothing is logged.
// - The app switcher is off by default. When the user turns it on, plain Alt+Tab and Alt+Shift+Tab
//   are swallowed and posted to the Blood loop as SWITCHBLADE_MENU_CMD_TAB_*; Alt release commits,
//   Escape cancels. Ctrl+Alt+Tab and every other shortcut pass through untouched, and the hook is
//   removed entirely when the setting is off again.
// - Solo Windows-key summon is off by default. VK_LWIN and VK_RWIN are never swallowed so OS
//   chords (Win+E, Win+L, Win+D, Win+Tab, Win+Shift+S) keep working natively and modifiers never
//   stick. A WH_MOUSE_LL hook is installed only while a solo tap is armed (so Win+click and
//   Win+scroll cancel it) and removed as soon as the tap cancels or finishes. On a clean tap
//   under 1000 ms, the unassigned 0xE8 mask key is sent right before letting Win-up through so
//   the Start menu stays closed. Recorder capture uses the same state machine while the panel is
//   foreground and auto-expires after 30 s so the hook can never stay stuck.
//
// Low-level hooks do not see input aimed at higher-integrity (elevated) processes, so these
// features follow the same limitation as other non-elevated Windows shortcut helpers.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "switchblade_abi.h"

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern void *ui_win_hwnd_for_host(uint64_t host);

#define SB_HK_KEY_OFFSET 4u
#define SB_HK_KEY_MASK 3u
#define SB_HK_QUICK_ESCAPE 1u
#define SB_HK_QUICK_CAPS 2u
#define SB_HK_QUICK_NS 1000000000ull
#define SB_HK_WIN_TAP_MS 1000ull
#define SB_HK_REC_TIMEOUT_MS 30000ull
#define SB_HK_TOGGLE_ID 1

#define SB_HK_MSG_RESET_HYPER (WM_APP + 21)
#define SB_HK_MSG_RESET_CMD_TAB (WM_APP + 22)
#define SB_HK_MSG_RESET_WIN (WM_APP + 23)
#define SB_HK_MSG_SYNC_REC (WM_APP + 24)
#define SB_HK_MSG_UNHOOK_MOUSE (WM_APP + 25)

#define SB_HK_MOD_CTRL 1u
#define SB_HK_MOD_ALT 2u
#define SB_HK_MOD_WIN 4u
#define SB_HK_MOD_SHIFT 8u

// Unassigned virtual key used to suppress bare Alt menu-bar and bare Win Start-menu activation.
#define SB_HK_MASK_VK 0xE8u
#define SB_HK_INJECT_TAG ((ULONG_PTR)0x5342484Bu)

// Lock order when both are held: g_hk_lifecycle -> g_hk_lock.
// The hook thread may only TryAcquire g_hk_lifecycle so hk_stop_locked never deadlocks waiting on it.
static SRWLOCK g_hk_lock = SRWLOCK_INIT;
static SRWLOCK g_hk_lifecycle = SRWLOCK_INIT;

static HANDLE g_hk_thread;
static DWORD g_hk_thread_id;
static HANDLE g_hk_ready;
static bool g_hk_thread_exited;
static bool g_hk_atexit;
static HHOOK g_hk_hook;

void switchblade_win_keys_shutdown(void);
static uint64_t g_hk_host;
static HWND g_hk_hwnd;
static bool g_hk_hyper_on;
static bool g_hk_cmd_tab_on;
static bool g_hk_win_summon_on;
static bool g_hk_rec_on;
static ULONGLONG g_hk_rec_deadline_ms;
static uint32_t g_hk_hyper_shift;
static uint32_t g_hk_hyper_quick;
static uint32_t g_hk_hyper_key;

// Hook-thread-only state. Reset messages let the UI thread clear a held key before stopping.
static bool h_hyper_held;
static bool h_hyper_chorded;
static ULONGLONG h_hyper_down_ms;
static uint32_t h_mods_down;
static bool h_cmd_tab_active;
static bool h_tab_down;

static WORD h_win_vk;
static bool h_win_for_rec;
static ULONGLONG h_win_down_ms;
static HHOOK h_mouse_hook;
static UINT_PTR h_rec_timer;
static uint64_t h_keys_down[4];

typedef struct {
    bool on;
    bool cmd_tab;
    bool win_summon;
    bool rec;
    ULONGLONG rec_deadline_ms;
    uint32_t shift;
    uint32_t quick;
    uint32_t key;
    uint64_t host;
    HWND hwnd;
} HkConfig;

// Caller holds g_hk_lock (shared or exclusive).
static bool hk_want_locked(void) {
    return g_hk_hyper_on || g_hk_cmd_tab_on || g_hk_win_summon_on || g_hk_rec_on;
}

static HkConfig hk_config(void) {
    HkConfig c;
    AcquireSRWLockShared(&g_hk_lock);
    c.on = g_hk_hyper_on;
    c.cmd_tab = g_hk_cmd_tab_on;
    c.win_summon = g_hk_win_summon_on;
    c.rec = g_hk_rec_on;
    c.rec_deadline_ms = g_hk_rec_deadline_ms;
    c.shift = g_hk_hyper_shift;
    c.quick = g_hk_hyper_quick;
    c.key = g_hk_hyper_key;
    c.host = g_hk_host;
    c.hwnd = g_hk_hwnd;
    ReleaseSRWLockShared(&g_hk_lock);
    return c;
}

static bool hk_phys_down(WORD vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static bool hk_is_extended(WORD vk) {
    return vk == VK_LWIN || vk == VK_RWIN || vk == VK_RMENU || vk == VK_RCONTROL;
}

static bool hk_is_modifier(DWORD vk) {
    return vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT
        || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL
        || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU
        || vk == VK_LWIN || vk == VK_RWIN;
}

static bool hk_send(WORD vk, bool up) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0u) | (hk_is_extended(vk) ? KEYEVENTF_EXTENDEDKEY : 0u);
    in.ki.dwExtraInfo = SB_HK_INJECT_TAG;
    return SendInput(1u, &in, sizeof(in)) == 1u;
}

static bool hk_send_mask(void) {
    if (!hk_send(SB_HK_MASK_VK, false)) return false;
    return hk_send(SB_HK_MASK_VK, true);
}

static WORD hk_mod_vk(uint32_t bit) {
    if (bit == SB_HK_MOD_CTRL) return VK_LCONTROL;
    if (bit == SB_HK_MOD_ALT) return VK_LMENU;
    if (bit == SB_HK_MOD_WIN) return VK_LWIN;
    return VK_LSHIFT;
}

// Inject the modifiers the chord needs unless that physical key already provides them.
static void hk_ensure_mods(uint32_t shift) {
    uint32_t want = SB_HK_MOD_CTRL | SB_HK_MOD_ALT | SB_HK_MOD_WIN;
    if (shift != 0u) want |= SB_HK_MOD_SHIFT;
    for (uint32_t bit = 1u; bit <= SB_HK_MOD_SHIFT; bit <<= 1u) {
        if ((want & bit) == 0u || (h_mods_down & bit) != 0u) continue;
        WORD vk = hk_mod_vk(bit);
        if (!hk_phys_down(vk)) {
            (void)hk_send(vk, false);
            h_mods_down |= bit;
        }
    }
}

static void hk_release_mods(bool chorded) {
    if (!chorded && (h_mods_down & (SB_HK_MOD_ALT | SB_HK_MOD_WIN)) != 0u) {
        (void)hk_send_mask();
    }
    for (uint32_t bit = SB_HK_MOD_SHIFT; bit; bit >>= 1u) {
        if ((h_mods_down & bit) != 0u) (void)hk_send(hk_mod_vk(bit), true);
    }
    h_mods_down = 0u;
}

static void hk_reset_hyper(void) {
    bool chorded = h_hyper_chorded;
    h_hyper_held = false;
    h_hyper_chorded = false;
    hk_release_mods(chorded);
}

static void hk_reset_cmd_tab(void) {
    h_cmd_tab_active = false;
    h_tab_down = false;
}

static void hk_unhook_mouse(void) {
    if (h_mouse_hook) {
        HHOOK h = h_mouse_hook;
        h_mouse_hook = NULL;
        (void)UnhookWindowsHookEx(h);
    }
}

static void hk_disarm_win(void) {
    h_win_vk = 0u;
    h_win_for_rec = false;
    h_win_down_ms = 0ull;
    hk_unhook_mouse();
}

static void hk_reset_win(void) {
    hk_disarm_win();
    memset(h_keys_down, 0, sizeof(h_keys_down));
}

static void hk_kill_rec_timer(void) {
    if (h_rec_timer != 0u) {
        (void)KillTimer(NULL, h_rec_timer);
        h_rec_timer = 0u;
    }
}

static bool hk_is_mouse_cancel(WPARAM wp) {
    return wp == WM_LBUTTONDOWN || wp == WM_LBUTTONUP
        || wp == WM_RBUTTONDOWN || wp == WM_RBUTTONUP
        || wp == WM_MBUTTONDOWN || wp == WM_MBUTTONUP
        || wp == WM_XBUTTONDOWN || wp == WM_XBUTTONUP
        || wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL;
}

// Installed on the hook thread only while a solo Win tap is armed. Disarms immediately on
// click/scroll (or once the 1 s hold window elapses) and defers UnhookWindowsHookEx to the
// hook thread's message loop so we never unhook WH_MOUSE_LL from inside its own callback.
static LRESULT CALLBACK hk_mouse_proc(int code, WPARAM wp, LPARAM lp) {
    HHOOK self = h_mouse_hook;
    if (code >= 0 && h_win_vk != 0u) {
        ULONGLONG now = GetTickCount64();
        bool expired = now < h_win_down_ms || (now - h_win_down_ms) >= SB_HK_WIN_TAP_MS;
        const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
        bool injected = m && (m->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0u;
        if (expired || (!injected && hk_is_mouse_cancel(wp))) {
            h_win_vk = 0u;
            h_win_for_rec = false;
            h_win_down_ms = 0ull;
            (void)PostThreadMessageW(GetCurrentThreadId(), SB_HK_MSG_UNHOOK_MOUSE, 0u, 0u);
        }
    }
    return CallNextHookEx(self, code, wp, lp);
}

static void hk_note_key_state(DWORD vk, bool down) {
    if (vk >= 256u || vk == VK_LWIN || vk == VK_RWIN || vk == SB_HK_MASK_VK) return;
    uint64_t bit = 1ull << (vk & 63u);
    if (down) h_keys_down[vk >> 6u] |= bit;
    else h_keys_down[vk >> 6u] &= ~bit;
}

// Standard physical keyboard and mouse VK ranges (excludes VK_PACKET, VK_PROCESSKEY, IME, and 0xE8).
static const struct { WORD lo; WORD hi; } k_hk_check_ranges[] = {
    { VK_LBUTTON, VK_XBUTTON2 },
    { VK_BACK, VK_TAB },
    { VK_RETURN, VK_RETURN },
    { VK_SHIFT, VK_CAPITAL },
    { VK_ESCAPE, VK_ESCAPE },
    { VK_SPACE, 'Z' },
    { VK_LWIN, VK_APPS },
    { VK_NUMPAD0, VK_F24 },
    { VK_NUMLOCK, VK_SCROLL },
    { VK_LSHIFT, VK_RMENU },
    { VK_OEM_1, VK_OEM_3 },
    { VK_OEM_4, VK_OEM_8 },
    { VK_OEM_102, VK_OEM_102 },
};

static bool hk_any_other_key_down(WORD self_vk) {
    if (h_hyper_held || h_cmd_tab_active || h_tab_down) return true;
    for (size_t r = 0u; r < sizeof(k_hk_check_ranges) / sizeof(k_hk_check_ranges[0]); r++) {
        for (WORD vk = k_hk_check_ranges[r].lo; vk <= k_hk_check_ranges[r].hi; vk++) {
            if (vk != self_vk && hk_phys_down(vk)) return true;
        }
    }
    // Also catch extra keys (media/browser/OEM) observed down by this hook, pruning stale bits
    // whose key-up was swallowed by an elevated window or desktop switch.
    for (uint32_t w = 0u; w < 4u; w++) {
        uint64_t mask = h_keys_down[w];
        while (mask != 0ull) {
            uint32_t b = (uint32_t)__builtin_ctzll(mask);
            uint64_t bit = 1ull << b;
            mask &= ~bit;
            WORD vk = (WORD)((w << 6u) | b);
            if (vk == self_vk || vk == SB_HK_MASK_VK) continue;
            if (hk_phys_down(vk)) return true;
            h_keys_down[w] &= ~bit;
        }
    }
    return false;
}

static bool hk_rec_live(const HkConfig *c, ULONGLONG now) {
    return c->rec && now < c->rec_deadline_ms;
}

static bool hk_rec_focused(const HkConfig *c) {
    return c->hwnd != NULL && GetForegroundWindow() == c->hwnd;
}

static void hk_post(uint64_t host, int64_t menu) {
    if (host != 0u) (void)blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0u, menu, 0);
}

// Never swallows VK_LWIN/VK_RWIN or any other key. Runs before Alt+Tab and Hyperkey so keys they
// swallow (e.g. Hyperkey pressed while Win is held) still cancel an armed Win tap.
static void hk_step_win(const HkConfig *c, const KBDLLHOOKSTRUCT *k, bool down) {
    DWORD vk = k->vkCode;
    if (vk == SB_HK_MASK_VK) return;

    bool is_win = (vk == VK_LWIN || vk == VK_RWIN);
    if (!is_win) {
        hk_note_key_state(vk, down);
        if (h_win_vk != 0u) hk_disarm_win();
        return;
    }

    ULONGLONG now = GetTickCount64();
    bool rec_on = hk_rec_live(c, now);
    if (!c->win_summon && !rec_on) {
        if (h_win_vk != 0u || h_mouse_hook != NULL) hk_disarm_win();
        return;
    }

    if (down) {
        // Because we never swallow Win, GetAsyncKeyState is already set on auto-repeat (and when
        // Win was held before the hook started), and clear on a fresh press even after a missed
        // key-up inside an elevated window.
        if (hk_phys_down((WORD)vk)) {
            if (h_win_vk == (WORD)vk && (now < h_win_down_ms || (now - h_win_down_ms) >= SB_HK_WIN_TAP_MS)) {
                hk_disarm_win();
            }
            return;
        }
        bool other_armed = (h_win_vk != 0u && h_win_vk != (WORD)vk);
        if (h_win_vk != 0u || h_mouse_hook != NULL) hk_disarm_win();
        if (other_armed) return;
        if ((k->flags & LLKHF_ALTDOWN) != 0u || hk_any_other_key_down((WORD)vk)) return;

        bool for_rec = rec_on && hk_rec_focused(c);
        if (!for_rec && !c->win_summon) return;

        h_win_vk = (WORD)vk;
        h_win_for_rec = for_rec;
        h_win_down_ms = now;
        if (!h_mouse_hook) {
            h_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, hk_mouse_proc, GetModuleHandleW(NULL), 0u);
        }
        return;
    }

    // Key-up: always drop any lingering mouse hook (e.g. if a deferred unhook is still queued).
    if (h_win_vk != (WORD)vk) {
        if (h_win_vk != 0u || h_mouse_hook != NULL) hk_disarm_win();
        return;
    }
    bool for_rec = h_win_for_rec;
    ULONGLONG down_ms = h_win_down_ms;
    hk_disarm_win();

    if (now < down_ms || (now - down_ms) >= SB_HK_WIN_TAP_MS) return;
    bool allowed = for_rec ? (rec_on && hk_rec_focused(c)) : c->win_summon;
    if (!allowed) return;
    // Send the unassigned mask key before letting Win-up through so Start stays closed.
    // If UIPI blocks SendInput (e.g. an elevated window just took focus), do not summon over Start.
    if (!hk_send_mask()) return;
    if (for_rec) {
        hk_post(c->host, SWITCHBLADE_MENU_WIN_KEY_TAP);
    } else if (c->host != 0u) {
        (void)blood_ui_post_event(c->host, SWITCHBLADE_EV_HOTKEY, 0u, SB_HK_TOGGLE_ID, 0);
    }
}

static WORD hk_hyper_vk(uint32_t key) {
    if (key == 1u) return VK_RCONTROL;
    if (key == 2u) return VK_RMENU;
    return VK_CAPITAL;
}

static void hk_quick_action(uint32_t quick) {
    if (quick == SB_HK_QUICK_ESCAPE) {
        (void)hk_send(VK_ESCAPE, false);
        (void)hk_send(VK_ESCAPE, true);
    } else if (quick == SB_HK_QUICK_CAPS) {
        (void)hk_send(VK_CAPITAL, false);
        (void)hk_send(VK_CAPITAL, true);
    }
}

static LRESULT CALLBACK hk_proc(int code, WPARAM wp, LPARAM lp) {
    if (code < 0) return CallNextHookEx(g_hk_hook, code, wp, lp);
    if (wp != WM_KEYDOWN && wp != WM_KEYUP && wp != WM_SYSKEYDOWN && wp != WM_SYSKEYUP) {
        return CallNextHookEx(g_hk_hook, code, wp, lp);
    }
    const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
    if (!k || (k->flags & LLKHF_INJECTED) != 0u || k->dwExtraInfo == SB_HK_INJECT_TAG) {
        return CallNextHookEx(g_hk_hook, code, wp, lp);
    }

    bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
    HkConfig c = hk_config();

    hk_step_win(&c, k, down);

    if (c.cmd_tab) {
        if (down && k->vkCode == VK_TAB) {
            bool alt = (k->flags & LLKHF_ALTDOWN) != 0u || hk_phys_down(VK_MENU);
            bool ctrl = hk_phys_down(VK_CONTROL);
            bool win = hk_phys_down(VK_LWIN) || hk_phys_down(VK_RWIN);
            if (alt && !ctrl && !win && !h_hyper_held) {
                bool shift = hk_phys_down(VK_SHIFT);
                h_cmd_tab_active = true;
                h_tab_down = true;
                hk_post(c.host, shift ? SWITCHBLADE_MENU_CMD_TAB_PREV : SWITCHBLADE_MENU_CMD_TAB_NEXT);
                return 1;
            }
        } else if (!down && k->vkCode == VK_TAB && h_tab_down) {
            h_tab_down = false;
            return 1;
        } else if (down && k->vkCode == VK_ESCAPE && h_cmd_tab_active) {
            h_cmd_tab_active = false;
            h_tab_down = false;
            (void)hk_send_mask();
            hk_post(c.host, SWITCHBLADE_MENU_CMD_TAB_CANCEL);
            return 1;
        } else if (!down && (k->vkCode == VK_MENU || k->vkCode == VK_LMENU || k->vkCode == VK_RMENU)
                   && h_cmd_tab_active) {
            h_cmd_tab_active = false;
            h_tab_down = false;
            (void)hk_send_mask();
            hk_post(c.host, SWITCHBLADE_MENU_CMD_TAB_COMMIT);
            // Let Alt-up reach the app after the mask key so its menu bar stays closed.
        }
    }

    if (c.on) {
        WORD hvk = hk_hyper_vk(c.key);
        // Suppressed keydowns are not reflected in GetAsyncKeyState. Track the
        // physical down/up pair here, ignoring repeats for the quick-tap timer.
        if (k->vkCode == hvk) {
            if (down) {
                if (h_hyper_held) return 1;
                h_hyper_held = true;
                h_hyper_chorded = false;
                h_hyper_down_ms = GetTickCount64();
                // Defer modifier injection until a non-modifier chord key is pressed so a bare
                // tap never emits Ctrl+Alt+Win(+Shift) (which launches Microsoft 365 on Windows 11).
                return 1;
            }
            if (h_hyper_held) {
                ULONGLONG now = GetTickCount64();
                bool chorded = h_hyper_chorded;
                bool quick = !chorded && c.quick != 0u
                    && (now - h_hyper_down_ms) * 1000000ull < SB_HK_QUICK_NS;
                h_hyper_held = false;
                h_hyper_chorded = false;
                hk_release_mods(chorded);
                if (quick) hk_quick_action(c.quick);
                return 1;
            }
        } else if (h_hyper_held && down && !hk_is_modifier(k->vkCode)) {
            h_hyper_chorded = true;
            hk_ensure_mods(c.shift);
        }
    }
    return CallNextHookEx(g_hk_hook, code, wp, lp);
}

// Re-sync the 30 s recorder safety timer on the hook thread. Returns true when recorder capture
// expired and nothing else wants the hook, so the hook thread has unhooked itself and should exit.
static bool hk_sync_rec_timer(void) {
    hk_kill_rec_timer();
    ULONGLONG now = GetTickCount64();
    bool rec_on = false;
    bool still_want = false;
    ULONGLONG rem_ms = 0ull;

    AcquireSRWLockExclusive(&g_hk_lock);
    if (g_hk_rec_on && now >= g_hk_rec_deadline_ms) {
        g_hk_rec_on = false;
        g_hk_rec_deadline_ms = 0ull;
    }
    rec_on = g_hk_rec_on;
    if (rec_on) rem_ms = g_hk_rec_deadline_ms - now;
    still_want = hk_want_locked();
    ReleaseSRWLockExclusive(&g_hk_lock);

    if (rec_on) {
        UINT delay = rem_ms > SB_HK_REC_TIMEOUT_MS ? (UINT)SB_HK_REC_TIMEOUT_MS : (UINT)(rem_ms > 0ull ? rem_ms : 1ull);
        h_rec_timer = SetTimer(NULL, 0u, delay, NULL);
        return false;
    }
    if (h_win_for_rec) hk_disarm_win();
    if (still_want) return false;

    hk_reset_win();
    if (!TryAcquireSRWLockExclusive(&g_hk_lifecycle)) {
        // UI thread is inside hk_refresh/shutdown; re-check shortly if it did not stop us.
        h_rec_timer = SetTimer(NULL, 0u, 100u, NULL);
        return false;
    }
    AcquireSRWLockShared(&g_hk_lock);
    still_want = hk_want_locked();
    ReleaseSRWLockShared(&g_hk_lock);
    bool exit_now = false;
    if (!still_want) {
        if (g_hk_hook) {
            (void)UnhookWindowsHookEx(g_hk_hook);
            g_hk_hook = NULL;
        }
        g_hk_thread_exited = true;
        exit_now = true;
    }
    ReleaseSRWLockExclusive(&g_hk_lifecycle);
    return exit_now;
}

static bool hk_handle_msg(UINT msg) {
    if (msg == SB_HK_MSG_RESET_HYPER) {
        hk_reset_hyper();
        return true;
    }
    if (msg == SB_HK_MSG_RESET_CMD_TAB) {
        hk_reset_cmd_tab();
        return true;
    }
    if (msg == SB_HK_MSG_RESET_WIN) {
        hk_reset_win();
        return true;
    }
    if (msg == SB_HK_MSG_UNHOOK_MOUSE) {
        if (h_win_vk == 0u) hk_unhook_mouse();
        return true;
    }
    return false;
}

// Win+L, Ctrl+Alt+Del, and UAC switch to a secure desktop where key-up events never reach
// our WH_KEYBOARD_LL hook. Clear held state and release injected modifiers on desktop switch.
static void CALLBACK hk_win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                       LONG id_object, LONG id_child,
                                       DWORD event_thread, DWORD event_time) {
    (void)hook;
    (void)hwnd;
    (void)id_object;
    (void)id_child;
    (void)event_thread;
    (void)event_time;
    if (event != EVENT_SYSTEM_DESKTOPSWITCH) return;
    DWORD tid = GetCurrentThreadId();
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_HYPER, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_CMD_TAB, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_WIN, 0u, 0u);
}

static DWORD WINAPI hk_thread_proc(LPVOID param) {
    (void)param;
    MSG msg;
    // Force this thread's input queue before the UI thread may PostThreadMessage WM_QUIT.
    (void)PeekMessageW(&msg, NULL, 0u, 0u, PM_NOREMOVE);
    g_hk_hook = SetWindowsHookExW(WH_KEYBOARD_LL, hk_proc, GetModuleHandleW(NULL), 0u);
    (void)SetEvent(g_hk_ready);
    if (!g_hk_hook) return 0u;
    HWINEVENTHOOK ev_hook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
                                            NULL, hk_win_event_proc, 0u, 0u, WINEVENT_OUTOFCONTEXT);
    if (!hk_sync_rec_timer()) {
        while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
            if (msg.message == SB_HK_MSG_SYNC_REC
                || (msg.message == WM_TIMER && msg.hwnd == NULL && h_rec_timer != 0u && msg.wParam == h_rec_timer)) {
                if (hk_sync_rec_timer()) break;
                continue;
            }
            if (hk_handle_msg(msg.message)) continue;
            (void)TranslateMessage(&msg);
            (void)DispatchMessageW(&msg);
        }
    }
    hk_kill_rec_timer();
    if (ev_hook) (void)UnhookWinEvent(ev_hook);
    hk_reset_win();
    if (g_hk_hook) (void)UnhookWindowsHookEx(g_hk_hook);
    g_hk_hook = NULL;
    hk_reset_hyper();
    hk_reset_cmd_tab();
    return 0u;
}

// Caller holds g_hk_lifecycle.
static void hk_stop_locked(void) {
    if (!g_hk_thread) return;
    if (g_hk_hook && !g_hk_thread_exited) (void)PostThreadMessageW(g_hk_thread_id, WM_QUIT, 0u, 0u);
    if (GetCurrentThreadId() != g_hk_thread_id) {
        (void)WaitForSingleObject(g_hk_thread, 5000u);
    }
    (void)CloseHandle(g_hk_thread);
    g_hk_thread = NULL;
    g_hk_thread_id = 0u;
    g_hk_thread_exited = false;
    if (g_hk_ready) {
        (void)CloseHandle(g_hk_ready);
        g_hk_ready = NULL;
    }
    g_hk_hook = NULL;
}

// Caller holds g_hk_lifecycle.
static bool hk_start_locked(void) {
    if (g_hk_thread) {
        if (!g_hk_thread_exited) return g_hk_hook != NULL;
        // Reap a thread that exited on its own after the recorder safety timeout.
        hk_stop_locked();
    }
    g_hk_thread_exited = false;
    g_hk_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_hk_ready) return false;
    g_hk_thread = CreateThread(NULL, 0u, hk_thread_proc, NULL, 0u, &g_hk_thread_id);
    if (!g_hk_thread) {
        (void)CloseHandle(g_hk_ready);
        g_hk_ready = NULL;
        return false;
    }
    (void)WaitForSingleObject(g_hk_ready, 5000u);
    if (!g_hk_hook) {
        (void)CloseHandle(g_hk_ready);
        g_hk_ready = NULL;
        (void)CloseHandle(g_hk_thread);
        g_hk_thread = NULL;
        g_hk_thread_id = 0u;
        return false;
    }
    if (!g_hk_atexit) {
        g_hk_atexit = true;
        (void)atexit(switchblade_win_keys_shutdown);
    }
    return true;
}

void switchblade_win_keys_shutdown(void) {
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_hyper_on = false;
    g_hk_cmd_tab_on = false;
    g_hk_win_summon_on = false;
    g_hk_rec_on = false;
    g_hk_rec_deadline_ms = 0ull;
    g_hk_hwnd = NULL;
    ReleaseSRWLockExclusive(&g_hk_lock);
    AcquireSRWLockExclusive(&g_hk_lifecycle);
    hk_stop_locked();
    ReleaseSRWLockExclusive(&g_hk_lifecycle);
}

static bool hk_refresh(void) {
    bool live = false;
    AcquireSRWLockExclusive(&g_hk_lifecycle);
    AcquireSRWLockShared(&g_hk_lock);
    bool want = hk_want_locked();
    ReleaseSRWLockShared(&g_hk_lock);
    if (want) {
        live = hk_start_locked();
    } else {
        hk_stop_locked();
    }
    ReleaseSRWLockExclusive(&g_hk_lifecycle);
    return live;
}

static void hk_post_msg(UINT msg) {
    AcquireSRWLockShared(&g_hk_lifecycle);
    DWORD tid = g_hk_thread_id;
    bool running = g_hk_thread != NULL && g_hk_hook != NULL && !g_hk_thread_exited;
    ReleaseSRWLockShared(&g_hk_lifecycle);
    if (!running || tid == 0u) return;
    (void)PostThreadMessageW(tid, msg, 0u, 0u);
}

uint64_t switchblade_mac_hyperkey_set(uint64_t host, uint64_t config, const uint8_t *apply,
                                      uint64_t apply_len, const uint8_t *restore,
                                      uint64_t restore_len, const uint8_t *marker,
                                      uint64_t marker_len) {
    (void)apply;
    (void)apply_len;
    (void)restore;
    (void)restore_len;
    (void)marker;
    (void)marker_len;
    bool on = (config & SWITCHBLADE_HYPERKEY_ON) != 0u;
    uint32_t shift = (config & SWITCHBLADE_HYPERKEY_SHIFT) != 0u ? 1u : 0u;
    uint32_t quick = (uint32_t)((config >> 2) & SB_HK_KEY_MASK);
    uint32_t key = (uint32_t)((config >> SB_HK_KEY_OFFSET) & SB_HK_KEY_MASK);
    if (quick > SB_HK_QUICK_CAPS) quick = 0u;
    if (key > 2u) key = 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_hyper_on = on;
    g_hk_hyper_shift = shift;
    g_hk_hyper_quick = quick;
    g_hk_hyper_key = key;
    if (host != 0u) g_hk_host = host;
    ReleaseSRWLockExclusive(&g_hk_lock);
    // A key change while Hyperkey is held lets go of the old chord before the new key takes over.
    hk_post_msg(SB_HK_MSG_RESET_HYPER);
    bool live = hk_refresh();
    if (!on) return 0u;
    return live ? SWITCHBLADE_HYPERKEY_ACTIVE : SWITCHBLADE_HYPERKEY_FAILED;
}

uint64_t switchblade_mac_hyperkey_read_mapping(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    (void)buf;
    (void)cap;
    return 0u;
}

uint64_t switchblade_win_keys_set_cmd_tab(uint64_t host, uint64_t enabled) {
    bool on = enabled != 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_cmd_tab_on = on;
    if (host != 0u) g_hk_host = host;
    ReleaseSRWLockExclusive(&g_hk_lock);
    if (!on) hk_post_msg(SB_HK_MSG_RESET_CMD_TAB);
    bool live = hk_refresh();
    return on && live ? 1u : 0u;
}

uint64_t switchblade_win_keys_set_summon(uint64_t host, uint64_t key_code, uint64_t mods) {
    bool on = (key_code == SWITCHBLADE_SUMMON_KEY_WIN && mods == 0u);
    HWND hwnd = (on && host != 0u) ? (HWND)ui_win_hwnd_for_host(host) : NULL;
    if (on && !hwnd) return 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    bool was_on = g_hk_win_summon_on;
    g_hk_win_summon_on = on;
    if (host != 0u) g_hk_host = host;
    if (hwnd) g_hk_hwnd = hwnd;
    ReleaseSRWLockExclusive(&g_hk_lock);
    if (!on && was_on) hk_post_msg(SB_HK_MSG_RESET_WIN);
    bool live = hk_refresh();
    if (on && !live) {
        AcquireSRWLockExclusive(&g_hk_lock);
        g_hk_win_summon_on = false;
        ReleaseSRWLockExclusive(&g_hk_lock);
        return 0u;
    }
    return on ? 1u : 0u;
}

uint64_t switchblade_mac_set_hotkey_recorder(uint64_t host, uint64_t enabled) {
    bool on = enabled != 0u;
    HWND hwnd = (on && host != 0u) ? (HWND)ui_win_hwnd_for_host(host) : NULL;
    if (on && !hwnd) return 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_rec_on = on;
    g_hk_rec_deadline_ms = on ? (GetTickCount64() + SB_HK_REC_TIMEOUT_MS) : 0ull;
    if (host != 0u) g_hk_host = host;
    if (hwnd) g_hk_hwnd = hwnd;
    ReleaseSRWLockExclusive(&g_hk_lock);
    bool live = hk_refresh();
    if (on && !live) {
        AcquireSRWLockExclusive(&g_hk_lock);
        g_hk_rec_on = false;
        g_hk_rec_deadline_ms = 0ull;
        ReleaseSRWLockExclusive(&g_hk_lock);
        return 0u;
    }
    if (live) hk_post_msg(SB_HK_MSG_SYNC_REC);
    return on ? 1u : 0u;
}
