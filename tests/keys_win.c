// Compile with clang -std=c23 -Ilibs/switchblade_host/mac tests/keys_win.c -luser32 -o .build/keys_test.exe
// Run the hook state machine and lifecycle directly. All hook, timer, clock, foreground, and input
// APIs are faked: no real hook is installed and no real input is read or sent.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    WORD vk;
    DWORD flags;
    ULONG_PTR extra;
} SentKey;

typedef struct {
    uint64_t kind;
    int64_t a;
} PostedEv;

static SentKey sent[128];
static size_t sent_n;
static UINT held;
static bool fake_send_fail;
static bool fake_phys[256];
static volatile LONG64 fake_now_ms = 10000;
static HWND fake_panel_hwnd = (HWND)(uintptr_t)0x1111u;
static HWND fake_fg_hwnd = (HWND)(uintptr_t)0x2222u;
static bool fake_kbd_hook_fail;
static volatile LONG fake_kbd_hooks_live;
static volatile LONG fake_kbd_hook_installs;
static volatile LONG fake_mouse_hooks_live;
static volatile LONG fake_mouse_hook_installs;
static volatile LONG fake_mouse_hook_unhooks;
static bool in_mouse_cb;
static volatile LONG64 fake_next_timer = 100;
static volatile LONG fake_timers_live;
static volatile UINT fake_last_timer_ms;

static PostedEv posted[64];
static size_t posted_n;
static int64_t last;

static void reset_sent(void) {
    sent_n = 0;
}

static void reset_posted(void) {
    posted_n = 0;
    last = 0;
}

static void reset_phys(void) {
    memset(fake_phys, 0, sizeof(fake_phys));
}

static size_t count_sent(WORD vk, bool up) {
    size_t n = 0;
    for (size_t i = 0; i < sent_n; i++) {
        bool is_up = (sent[i].flags & KEYEVENTF_KEYUP) != 0u;
        if (sent[i].vk == vk && is_up == up) n++;
    }
    return n;
}

static SHORT fake_state(int vk) {
    if (vk >= 0 && vk < 256 && fake_phys[vk]) return (SHORT)0x8000;
    return 0;
}

static UINT fake_send(UINT count, INPUT *in, int size) {
    assert(count == 1 && size == sizeof(INPUT));
    if (fake_send_fail) return 0;
    assert(sent_n < sizeof(sent) / sizeof(sent[0]));
    sent[sent_n++] = (SentKey){
        .vk = in->ki.wVk,
        .flags = in->ki.dwFlags,
        .extra = in->ki.dwExtraInfo,
    };
    if (in->ki.dwFlags & KEYEVENTF_KEYUP) { assert(held); held--; }
    else held++;
    return 1;
}

static LRESULT fake_next(HHOOK h, int code, WPARAM wp, LPARAM lp) {
    (void)h; (void)code; (void)wp; (void)lp;
    return 0;
}

static ULONGLONG fake_tick64(void) {
    return (ULONGLONG)InterlockedCompareExchange64(&fake_now_ms, 0, 0);
}

static void advance_ms(ULONGLONG delta) {
    (void)InterlockedExchangeAdd64(&fake_now_ms, (LONG64)delta);
}

static HWND fake_get_fg(void) {
    return fake_fg_hwnd;
}

#define FAKE_KBD_HOOK   ((HHOOK)(uintptr_t)0xBEEF0001u)
#define FAKE_MOUSE_HOOK ((HHOOK)(uintptr_t)0xBEEF0002u)

static HHOOK fake_set_hook(int id, HOOKPROC fn, HMODULE mod, DWORD tid) {
    (void)fn; (void)mod;
    assert(tid == 0u);
    if (id == WH_KEYBOARD_LL) {
        if (fake_kbd_hook_fail) return NULL;
        InterlockedIncrement(&fake_kbd_hooks_live);
        InterlockedIncrement(&fake_kbd_hook_installs);
        return FAKE_KBD_HOOK;
    }
    if (id == WH_MOUSE_LL) {
        assert(fake_mouse_hooks_live == 0);
        InterlockedIncrement(&fake_mouse_hooks_live);
        InterlockedIncrement(&fake_mouse_hook_installs);
        return FAKE_MOUSE_HOOK;
    }
    assert(0 && "unexpected hook id");
    return NULL;
}

static BOOL fake_unhook(HHOOK h) {
    if (h == FAKE_KBD_HOOK) {
        assert(InterlockedDecrement(&fake_kbd_hooks_live) >= 0);
        return TRUE;
    }
    if (h == FAKE_MOUSE_HOOK) {
        // Must never unhook WH_MOUSE_LL while its own callback is on the stack.
        assert(!in_mouse_cb);
        assert(InterlockedDecrement(&fake_mouse_hooks_live) >= 0);
        InterlockedIncrement(&fake_mouse_hook_unhooks);
        return TRUE;
    }
    assert(0 && "unexpected hook handle");
    return FALSE;
}

static HWINEVENTHOOK fake_set_win_event(DWORD mn, DWORD mx, HMODULE m, WINEVENTPROC fn, DWORD pid, DWORD tid, DWORD fl) {
    (void)mn; (void)mx; (void)m; (void)fn; (void)pid; (void)tid; (void)fl;
    return (HWINEVENTHOOK)(uintptr_t)0xCAFE0001u;
}

static BOOL fake_unhook_win_event(HWINEVENTHOOK h) {
    assert(h == (HWINEVENTHOOK)(uintptr_t)0xCAFE0001u);
    return TRUE;
}

static UINT_PTR fake_set_timer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC fn) {
    assert(hwnd == NULL && id == 0u && fn == NULL);
    fake_last_timer_ms = elapse;
    InterlockedIncrement(&fake_timers_live);
    return (UINT_PTR)InterlockedIncrement64(&fake_next_timer);
}

static BOOL fake_kill_timer(HWND hwnd, UINT_PTR id) {
    assert(hwnd == NULL && id != 0u);
    assert(InterlockedDecrement(&fake_timers_live) >= 0);
    return TRUE;
}

#define SendInput fake_send
#define GetAsyncKeyState fake_state
#define CallNextHookEx fake_next
#define GetTickCount64 fake_tick64
#define GetForegroundWindow fake_get_fg
#define SetWindowsHookExW fake_set_hook
#define UnhookWindowsHookEx fake_unhook
#define SetWinEventHook fake_set_win_event
#define UnhookWinEvent fake_unhook_win_event
#define SetTimer fake_set_timer
#define KillTimer fake_kill_timer
#include "../libs/switchblade_host/win/keys_win.c"

uint64_t blood_ui_post_event(uint64_t h, uint64_t k, uint64_t m, int64_t a, int64_t b) {
    (void)h; (void)m; (void)b;
    last = a;
    if (posted_n < sizeof(posted) / sizeof(posted[0])) {
        posted[posted_n++] = (PostedEv){ .kind = k, .a = a };
    }
    return 1;
}

void *ui_win_hwnd_for_host(uint64_t h) {
    return h == 1u ? (void *)fake_panel_hwnd : NULL;
}

static LRESULT press_ex(WORD key, WPARAM event, DWORD flags, ULONG_PTR extra) {
    KBDLLHOOKSTRUCT k = { .vkCode = key, .flags = flags, .dwExtraInfo = extra };
    return hk_proc(HC_ACTION, event, (LPARAM)&k);
}

static LRESULT press(WORD key, WPARAM event, DWORD flags) {
    return press_ex(key, event, flags, 0);
}

// Like real Windows, non-swallowed non-injected key events update GetAsyncKeyState after the hook returns.
static LRESULT phys_key(WORD key, WPARAM event, DWORD flags) {
    LRESULT r = press_ex(key, event, flags, 0);
    if (r == 0 && (flags & LLKHF_INJECTED) == 0u && key < 256u) {
        bool down = (event == WM_KEYDOWN || event == WM_SYSKEYDOWN);
        fake_phys[key] = down;
    }
    return r;
}

static LRESULT mouse_ev(WPARAM wp, DWORD flags) {
    MSLLHOOKSTRUCT m = { .flags = flags };
    in_mouse_cb = true;
    LRESULT r = hk_mouse_proc(HC_ACTION, wp, (LPARAM)&m);
    in_mouse_cb = false;
    return r;
}

static void drain_hook_msgs(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, SB_HK_MSG_RESET_HYPER, SB_HK_MSG_UNHOOK_MOUSE, PM_REMOVE)) {
        if (msg.message == SB_HK_MSG_SYNC_REC) (void)hk_sync_rec_timer();
        else assert(hk_handle_msg(msg.message));
    }
}

static void assert_all_tagged(void) {
    for (size_t i = 0; i < sent_n; i++) {
        assert(sent[i].extra == SB_HK_INJECT_TAG);
    }
}

static void assert_mask_only(void) {
    assert(held == 0 && sent_n == 2);
    assert(sent[0].vk == SB_HK_MASK_VK && !(sent[0].flags & KEYEVENTF_KEYUP));
    assert(sent[1].vk == SB_HK_MASK_VK && (sent[1].flags & KEYEVENTF_KEYUP));
    assert_all_tagged();
}

static void assert_no_hyper_mods(void) {
    assert(count_sent(VK_LCONTROL, false) == 0 && count_sent(VK_LCONTROL, true) == 0);
    assert(count_sent(VK_LMENU, false) == 0 && count_sent(VK_LMENU, true) == 0);
    assert(count_sent(VK_LWIN, false) == 0 && count_sent(VK_LWIN, true) == 0);
    assert(count_sent(VK_LSHIFT, false) == 0 && count_sent(VK_LSHIFT, true) == 0);
}

static void reset_win_case(void) {
    hk_reset_win();
    hk_reset_hyper();
    hk_reset_cmd_tab();
    drain_hook_msgs();
    reset_phys();
    reset_sent();
    reset_posted();
    fake_send_fail = false;
    fake_fg_hwnd = (HWND)(uintptr_t)0x2222u;
    advance_ms(5000ull);
    assert(fake_mouse_hooks_live == 0 && h_mouse_hook == NULL && h_win_vk == 0u);
}

static void test_solo_win_tap(void) {
    // 0xE8 must stay unassigned so shell_win.c never translates the mask key into EV_KEY/text.
    assert(MapVirtualKeyW(SB_HK_MASK_VK, MAPVK_VK_TO_CHAR) == 0u);

    g_hk_host = 1;
    g_hk_hwnd = fake_panel_hwnd;
    g_hk_hyper_on = false;
    g_hk_cmd_tab_on = false;
    g_hk_win_summon_on = false;
    g_hk_rec_on = false;

    // 10. Off by default: solo LWin tap passes through with no mouse hook, mask, or event.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 0);
    advance_ms(80ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // 11. Solo LWin and solo RWin taps mask Start (0xE8) and post EV_HOTKEY(1), never swallowing Win.
    g_hk_win_summon_on = true;
    const WORD wins[2] = { VK_LWIN, VK_RWIN };
    for (int i = 0; i < 2; i++) {
        reset_win_case();
        assert(phys_key(wins[i], WM_KEYDOWN, 0) == 0);
        assert(h_win_vk == wins[i] && fake_mouse_hooks_live == 1 && sent_n == 0 && posted_n == 0);
        advance_ms(120ull);
        assert(phys_key(wins[i], WM_KEYUP, 0) == 0);
        assert(h_win_vk == 0u && fake_mouse_hooks_live == 0);
        assert_mask_only();
        assert(posted_n == 1 && posted[0].kind == SWITCHBLADE_EV_HOTKEY && posted[0].a == SB_HK_TOGGLE_ID);
    }

    // 12. Auto-repeat neither cancels nor resets the 1000 ms press timestamp.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0);
    advance_ms(500ull);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN && fake_mouse_hooks_live == 1);
    advance_ms(499ull); // 999 ms total (< 1000 ms)
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0);
    assert_mask_only();
    assert(posted_n == 1 && posted[0].kind == SWITCHBLADE_EV_HOTKEY && fake_mouse_hooks_live == 0);

    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0);
    advance_ms(600ull);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN);
    advance_ms(400ull); // 1000 ms total (>= 1000 ms), only 400 ms since repeat
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // 13. Hold >= 1000 ms without repeat does NOT summon and does NOT mask (Start opens normally).
    reset_win_case();
    assert(phys_key(VK_RWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    advance_ms(1000ull);
    assert(phys_key(VK_RWIN, WM_KEYUP, 0) == 0);
    assert(sent_n == 0 && posted_n == 0 && fake_mouse_hooks_live == 0);

    // 14. Win+E chord (and auto-repeat after E is released) never swallows, re-arms, masks, or summons.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    advance_ms(50ull);
    assert(phys_key('E', WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(phys_key('E', WM_KEYUP, 0) == 0);
    advance_ms(50ull);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // 15. Win+L chord and Win+Shift (modifier-only chord) cancel without masking.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0);
    assert(phys_key('L', WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    hk_win_event_proc(NULL, EVENT_SYSTEM_DESKTOPSWITCH, NULL, 0, 0, 0, 0);
    drain_hook_msgs();
    reset_phys(); // unlocked on a clean desktop
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
    // Next clean tap works.
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0);
    advance_ms(50ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 1);

    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0);
    assert(phys_key(VK_LSHIFT, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LSHIFT, WM_KEYUP, 0) == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // 16. Both Win keys together (both orders) cancel and never fire.
    for (int i = 0; i < 2; i++) {
        WORD first = wins[i], second = wins[1 - i];
        reset_win_case();
        assert(phys_key(first, WM_KEYDOWN, 0) == 0 && h_win_vk == first && fake_mouse_hooks_live == 1);
        assert(phys_key(second, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
        assert(phys_key(first, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
        assert(phys_key(second, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
    }

    // 17. Pressing Win while another modifier, key, mouse button, or extra key is already held.
    const WORD pre_held[] = { VK_LSHIFT, VK_LCONTROL, VK_LMENU, 'A', VK_LBUTTON };
    for (size_t i = 0; i < sizeof(pre_held) / sizeof(pre_held[0]); i++) {
        reset_win_case();
        fake_phys[pre_held[i]] = true;
        assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
        assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
    }
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_SYSKEYDOWN, LLKHF_ALTDOWN) == 0 && h_win_vk == 0u);
    assert(phys_key(VK_LWIN, WM_SYSKEYUP, LLKHF_ALTDOWN) == 0 && sent_n == 0 && posted_n == 0);

    // Extra media key tracked in h_keys_down blocks while held, and is pruned if released unseen.
    reset_win_case();
    assert(phys_key(VK_VOLUME_UP, WM_KEYDOWN, 0) == 0);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 0);
    fake_phys[VK_VOLUME_UP] = false; // released inside an elevated window (no WM_KEYUP)
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN);
    advance_ms(40ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 1);

    // Missed LWin key-up in an elevated window does not poison the next fresh LWin tap.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN);
    fake_phys[VK_LWIN] = false; // released unseen
    advance_ms(5000ull);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN && fake_mouse_hooks_live == 1);
    advance_ms(60ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 1 && fake_mouse_hooks_live == 0);

    // Hyperkey interaction: Hyper held blocks Win; pressing Hyper while Win is armed cancels Win.
    g_hk_hyper_on = true;
    g_hk_hyper_quick = 0u;
    reset_win_case();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) == 1);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 0);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) == 1);

    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN);
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) == 1 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) == 1);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 0 && sent_n == 0);
    g_hk_hyper_on = false;

    // 18. Win+click and Win+scroll cancel and defer mouse-hook removal; WM_MOUSEMOVE does not cancel.
    const WPARAM mouse_cancels[] = { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN, WM_XBUTTONDOWN, WM_MOUSEWHEEL, WM_MOUSEHWHEEL };
    for (size_t i = 0; i < sizeof(mouse_cancels) / sizeof(mouse_cancels[0]); i++) {
        reset_win_case();
        assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
        assert(mouse_ev(mouse_cancels[i], 0) == 0);
        assert(h_win_vk == 0u && fake_mouse_hooks_live == 1); // deferred until loop drains
        drain_hook_msgs();
        assert(fake_mouse_hooks_live == 0 && h_mouse_hook == NULL);
        assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
    }

    // Stale deferred SB_HK_MSG_UNHOOK_MOUSE does not drop a newer armed tap's mouse hook.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    assert(mouse_ev(WM_LBUTTONDOWN, 0) == 0 && h_win_vk == 0u);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    drain_hook_msgs();
    assert(h_win_vk == VK_LWIN && fake_mouse_hooks_live == 1);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 1 && fake_mouse_hooks_live == 0);

    // Mouse move and injected click while < 1000 ms keep the tap armed.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    advance_ms(100ull);
    assert(mouse_ev(WM_MOUSEMOVE, 0) == 0 && h_win_vk == VK_LWIN);
    assert(mouse_ev(WM_LBUTTONDOWN, LLMHF_INJECTED) == 0 && h_win_vk == VK_LWIN);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 1 && fake_mouse_hooks_live == 0);

    // Mouse move at >= 1000 ms drops the armed tap and defers unhooking the mouse hook.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    advance_ms(1000ull);
    assert(mouse_ev(WM_MOUSEMOVE, 0) == 0 && h_win_vk == 0u);
    drain_hook_msgs();
    assert(fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // 19. Injected keys, our own tag, and 0xE8 mask key neither arm nor cancel a tap.
    reset_win_case();
    assert(press(VK_LWIN, WM_KEYDOWN, LLKHF_INJECTED) == 0 && h_win_vk == 0u);
    assert(press_ex(VK_LWIN, WM_KEYDOWN, 0, SB_HK_INJECT_TAG) == 0 && h_win_vk == 0u);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN);
    assert(press('E', WM_KEYDOWN, LLKHF_INJECTED) == 0 && h_win_vk == VK_LWIN);
    assert(press_ex(SB_HK_MASK_VK, WM_KEYDOWN, 0, SB_HK_INJECT_TAG) == 0 && h_win_vk == VK_LWIN);
    assert(press(SB_HK_MASK_VK, WM_KEYDOWN, 0) == 0 && h_win_vk == VK_LWIN);
    assert(press(SB_HK_MASK_VK, WM_KEYUP, 0) == 0 && h_win_vk == VK_LWIN);
    advance_ms(50ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && posted_n == 1);

    // 20. UIPI-blocked SendInput skips posting summon (avoids opening over Start).
    reset_win_case();
    fake_send_fail = true;
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0);
    advance_ms(50ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0 && held == 0);

    // 21. Disarm on disable mid-tap and via SB_HK_MSG_RESET_WIN.
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    g_hk_win_summon_on = false;
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0 && fake_mouse_hooks_live == 0);

    g_hk_win_summon_on = true;
    reset_win_case();
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && fake_mouse_hooks_live == 1);
    assert(hk_handle_msg(SB_HK_MSG_RESET_WIN) && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // 22. Recorder capture: foreground-only, masks Start, posts MENU_WIN_KEY_TAP, cancels & times out at 30 s.
    for (int summon_on = 0; summon_on <= 1; summon_on++) {
        g_hk_win_summon_on = (summon_on != 0);
        reset_win_case();
        g_hk_rec_on = true;
        g_hk_rec_deadline_ms = fake_tick64() + SB_HK_REC_TIMEOUT_MS;
        fake_fg_hwnd = fake_panel_hwnd;
        assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_for_rec);
        advance_ms(80ull);
        assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0);
        assert_mask_only();
        assert(posted_n == 1 && posted[0].kind == SWITCHBLADE_EV_MENU && posted[0].a == SWITCHBLADE_MENU_WIN_KEY_TAP);
    }

    // Unfocused panel does not capture for recorder (and doesn't hijack Win when summon is off).
    g_hk_win_summon_on = false;
    reset_win_case();
    g_hk_rec_on = true;
    g_hk_rec_deadline_ms = fake_tick64() + SB_HK_REC_TIMEOUT_MS;
    fake_fg_hwnd = (HWND)(uintptr_t)0x9999u;
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u && fake_mouse_hooks_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);

    // Focus lost mid-tap cancels recorder capture.
    reset_win_case();
    g_hk_rec_on = true;
    g_hk_rec_deadline_ms = fake_tick64() + SB_HK_REC_TIMEOUT_MS;
    fake_fg_hwnd = fake_panel_hwnd;
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_for_rec);
    fake_fg_hwnd = (HWND)(uintptr_t)0x9999u;
    advance_ms(50ull);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0 && fake_mouse_hooks_live == 0);

    // Recorder 30 s timeout: expires in hk_proc and self-unhooks via hk_sync_rec_timer.
    reset_win_case();
    g_hk_rec_on = true;
    g_hk_rec_deadline_ms = fake_tick64() + SB_HK_REC_TIMEOUT_MS;
    g_hk_hook = fake_set_hook(WH_KEYBOARD_LL, hk_proc, NULL, 0u);
    assert(!hk_sync_rec_timer() && h_rec_timer != 0u && fake_last_timer_ms == SB_HK_REC_TIMEOUT_MS);
    fake_fg_hwnd = fake_panel_hwnd;
    advance_ms(SB_HK_REC_TIMEOUT_MS);
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_vk == 0u);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
    assert(hk_sync_rec_timer());
    assert(!g_hk_rec_on && g_hk_hook == NULL && g_hk_thread_exited && fake_kbd_hooks_live == 0 && fake_timers_live == 0);
    g_hk_thread_exited = false;

    // Recorder close while win_summon is on disarms a recorder tap without stopping the hook.
    g_hk_win_summon_on = true;
    reset_win_case();
    g_hk_rec_on = true;
    g_hk_rec_deadline_ms = fake_tick64() + SB_HK_REC_TIMEOUT_MS;
    fake_fg_hwnd = fake_panel_hwnd;
    assert(phys_key(VK_LWIN, WM_KEYDOWN, 0) == 0 && h_win_for_rec && fake_mouse_hooks_live == 1);
    g_hk_rec_on = false;
    g_hk_rec_deadline_ms = 0ull;
    assert(!hk_sync_rec_timer() && h_win_vk == 0u && fake_mouse_hooks_live == 0 && fake_timers_live == 0);
    assert(phys_key(VK_LWIN, WM_KEYUP, 0) == 0 && sent_n == 0 && posted_n == 0);
    g_hk_win_summon_on = false;

    // 23. Public lifecycle entry points (with faked hooks): null/headless guard, hook fail, switch-away, reap.
    reset_win_case();
    assert(switchblade_win_keys_set_summon(0u, SWITCHBLADE_SUMMON_KEY_WIN, 0u) == 0u);
    assert(switchblade_win_keys_set_summon(2u, SWITCHBLADE_SUMMON_KEY_WIN, 0u) == 0u); // headless (no HWND)
    assert(switchblade_win_keys_set_summon(1u, SWITCHBLADE_SUMMON_KEY_WIN, 4u) == 0u); // non-zero mods
    assert(switchblade_mac_set_hotkey_recorder(0u, 1u) == 0u);
    assert(switchblade_mac_set_hotkey_recorder(2u, 1u) == 0u);
    assert(fake_kbd_hooks_live == 0 && g_hk_thread == NULL);

    fake_kbd_hook_fail = true;
    assert(switchblade_win_keys_set_summon(1u, SWITCHBLADE_SUMMON_KEY_WIN, 0u) == 0u && !g_hk_win_summon_on);
    assert(switchblade_mac_set_hotkey_recorder(1u, 1u) == 0u && !g_hk_rec_on);
    fake_kbd_hook_fail = false;

    assert(switchblade_win_keys_set_summon(1u, SWITCHBLADE_SUMMON_KEY_WIN, 0u) == 1u);
    assert(g_hk_win_summon_on && fake_kbd_hooks_live == 1);
    // Switching away to a normal chord (Alt+Space: 49, 4) disarms and removes the hook thread.
    assert(switchblade_win_keys_set_summon(1u, 49u, 4u) == 0u);
    assert(!g_hk_win_summon_on && fake_kbd_hooks_live == 0 && g_hk_thread == NULL);

    // Recorder self-exit after timeout can be cleanly reaped and restarted.
    assert(switchblade_mac_set_hotkey_recorder(1u, 1u) == 1u && fake_kbd_hooks_live == 1);
    HANDLE first_thread = g_hk_thread;
    advance_ms(SB_HK_REC_TIMEOUT_MS + 1ull);
    hk_post_msg(SB_HK_MSG_SYNC_REC);
    assert(WaitForSingleObject(first_thread, 5000u) == WAIT_OBJECT_0);
    assert(!g_hk_rec_on && fake_kbd_hooks_live == 0 && fake_timers_live == 0 && g_hk_thread_exited);
    assert(switchblade_mac_set_hotkey_recorder(1u, 1u) == 1u && fake_kbd_hooks_live == 1 && !g_hk_thread_exited);
    assert(switchblade_mac_set_hotkey_recorder(1u, 0u) == 0u && fake_kbd_hooks_live == 0 && g_hk_thread == NULL);
    assert(fake_timers_live == 0 && fake_mouse_hooks_live == 0);
    assert(fake_mouse_hook_installs == fake_mouse_hook_unhooks && fake_mouse_hook_installs > 0);
}

int main(void) {
    MSG msg;
    (void)PeekMessageW(&msg, NULL, 0u, 0u, PM_NOREMOVE);

    g_hk_host = 1;
    g_hk_hyper_on = true;
    g_hk_hyper_shift = 0;
    g_hk_hyper_quick = SB_HK_QUICK_ESCAPE;

    // 1. Injected input and our own injection tag pass through untouched.
    reset_sent();
    assert(!press(VK_CAPITAL, WM_KEYDOWN, LLKHF_INJECTED) && held == 0 && sent_n == 0);
    assert(!press_ex(VK_CAPITAL, WM_KEYDOWN, 0, SB_HK_INJECT_TAG) && held == 0 && sent_n == 0);

    // 2. Quick tap defers modifier injection: zero Ctrl+Alt+Win(+Shift) emitted (no Office key).
    for (uint32_t shift = 0; shift <= 1; shift++) {
        g_hk_hyper_shift = shift;
        reset_sent();
        assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
        assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
        assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);
        assert_no_hyper_mods();
        assert(count_sent(SB_HK_MASK_VK, false) == 0);
        assert(sent_n == 2 && sent[0].vk == VK_ESCAPE && !(sent[0].flags & KEYEVENTF_KEYUP));
        assert(sent[1].vk == VK_ESCAPE && (sent[1].flags & KEYEVENTF_KEYUP));
        assert_all_tagged();
    }

    // 3. Pressing only a modifier while holding Hyperkey still does not inject Ctrl+Alt+Win.
    g_hk_hyper_shift = 0;
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && sent_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYUP, 0) && held == 0 && sent_n == 0);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);
    assert_no_hyper_mods();

    // 4. Chord injection happens on the first non-modifier key; VK_LWIN carries KEYEVENTF_EXTENDEDKEY.
    g_hk_hyper_shift = 1;
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(!press('T', WM_KEYDOWN, 0) && held == 4);
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 4 && sent_n == 4);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);
    assert(count_sent(VK_ESCAPE, false) == 0);
    assert(count_sent(SB_HK_MASK_VK, false) == 0);
    assert(count_sent(VK_LCONTROL, false) == 1 && count_sent(VK_LCONTROL, true) == 1);
    assert(count_sent(VK_LMENU, false) == 1 && count_sent(VK_LMENU, true) == 1);
    assert(count_sent(VK_LWIN, false) == 1 && count_sent(VK_LWIN, true) == 1);
    assert(count_sent(VK_LSHIFT, false) == 1 && count_sent(VK_LSHIFT, true) == 1);
    for (size_t i = 0; i < sent_n; i++) {
        bool ext = (sent[i].flags & KEYEVENTF_EXTENDEDKEY) != 0u;
        assert(ext == (sent[i].vk == VK_LWIN));
    }
    assert_all_tagged();

    // 5. Extended key flag also applies to VK_RWIN, VK_RMENU, and VK_RCONTROL.
    reset_sent();
    const WORD ext_vks[] = { VK_LWIN, VK_RWIN, VK_RMENU, VK_RCONTROL };
    for (size_t i = 0; i < sizeof(ext_vks) / sizeof(ext_vks[0]); i++) {
        (void)hk_send(ext_vks[i], false);
        (void)hk_send(ext_vks[i], true);
    }
    assert(held == 0 && sent_n == 8);
    for (size_t i = 0; i < sent_n; i++) {
        assert((sent[i].flags & KEYEVENTF_EXTENDEDKEY) != 0u);
    }
    assert_all_tagged();

    // 6. Releasing injected Alt/Win without a consuming chord emits the mask key first.
    reset_sent();
    hk_ensure_mods(0);
    assert(held == 3);
    reset_sent();
    hk_release_mods(false);
    assert(held == 0 && sent_n == 5);
    assert(sent[0].vk == SB_HK_MASK_VK && !(sent[0].flags & KEYEVENTF_KEYUP));
    assert(sent[1].vk == SB_HK_MASK_VK && (sent[1].flags & KEYEVENTF_KEYUP));
    assert(sent[2].vk == VK_LWIN && (sent[2].flags & KEYEVENTF_KEYUP));
    assert(sent[3].vk == VK_LMENU && (sent[3].flags & KEYEVENTF_KEYUP));
    assert(sent[4].vk == VK_LCONTROL && (sent[4].flags & KEYEVENTF_KEYUP));
    assert_all_tagged();

    // 7. Opt-in Alt+Tab passes through when off, and masks Alt-up on commit and cancel when on.
    g_hk_hyper_shift = 0;
    last = 0;
    reset_sent();
    assert(!press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == 0 && sent_n == 0);

    g_hk_cmd_tab_on = true;
    assert(press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == SWITCHBLADE_MENU_CMD_TAB_NEXT);
    assert(press(VK_TAB, WM_SYSKEYUP, LLKHF_ALTDOWN));
    reset_sent();
    assert(!press(VK_LMENU, WM_SYSKEYUP, 0) && last == SWITCHBLADE_MENU_CMD_TAB_COMMIT);
    assert_mask_only();

    assert(press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == SWITCHBLADE_MENU_CMD_TAB_NEXT);
    reset_sent();
    assert(press(VK_ESCAPE, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == SWITCHBLADE_MENU_CMD_TAB_CANCEL);
    assert_mask_only();

    // Hyperkey+Alt+Tab is treated as a Hyperkey chord, not hijacked by the Alt+Tab switcher.
    last = 0;
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0));
    assert(!press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == 0 && held == 3);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);

    // 8. Desktop switch (Win+L / Ctrl+Alt+Del / UAC) posts all resets, releases held modifiers,
    //    and disarms an armed solo Win tap + mouse hook.
    reset_sent();
    g_hk_win_summon_on = true;
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0));
    assert(!press('T', WM_KEYDOWN, 0) && held == 3);
    h_cmd_tab_active = true;
    h_tab_down = true;
    h_win_vk = VK_LWIN;
    h_mouse_hook = fake_set_hook(WH_MOUSE_LL, hk_mouse_proc, NULL, 0u);

    hk_win_event_proc(NULL, EVENT_SYSTEM_FOREGROUND, NULL, 0, 0, 0, 0);
    assert(!PeekMessageW(&msg, NULL, SB_HK_MSG_RESET_HYPER, SB_HK_MSG_RESET_WIN, PM_REMOVE));

    hk_win_event_proc(NULL, EVENT_SYSTEM_DESKTOPSWITCH, NULL, 0, 0, 0, 0);
    bool got_hyper = false;
    bool got_cmd_tab = false;
    bool got_win = false;
    while (PeekMessageW(&msg, NULL, SB_HK_MSG_RESET_HYPER, SB_HK_MSG_RESET_WIN, PM_REMOVE)) {
        if (msg.message == SB_HK_MSG_RESET_HYPER) got_hyper = true;
        if (msg.message == SB_HK_MSG_RESET_CMD_TAB) got_cmd_tab = true;
        if (msg.message == SB_HK_MSG_RESET_WIN) got_win = true;
        assert(hk_handle_msg(msg.message));
    }
    assert(got_hyper && got_cmd_tab && got_win);
    assert(held == 0 && h_mods_down == 0u);
    assert(!h_hyper_held && !h_hyper_chorded && !h_cmd_tab_active && !h_tab_down);
    assert(h_win_vk == 0u && h_mouse_hook == NULL && fake_mouse_hooks_live == 0);

    // 9. Shutdown clears enabled flags cleanly when no hook thread is running.
    g_hk_rec_on = true;
    switchblade_win_keys_shutdown();
    assert(!g_hk_hyper_on && !g_hk_cmd_tab_on && !g_hk_win_summon_on && !g_hk_rec_on);

    test_solo_win_tap();

    puts("PASS: Hyperkey, Alt+Tab, solo Win-key tap, mouse hook lifecycle, recorder capture/timeout, desktop-switch reset, and shutdown");
}
