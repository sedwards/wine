/*
 * Experimental Wine RDP driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <string.h>

#include "ntstatus.h"
#include "rdpdrv.h"
#include "rdp_transport.h"

WINE_DEFAULT_DEBUG_CHANNEL(rdpdrv);

/* RDP protocol wire flags, deliberately isolated from WinPR headers. */
#define RDP_KEY_EXTENDED 0x0100
#define RDP_KEY_EXTENDED1 0x0200
#define RDP_KEY_RELEASE 0x8000
#define RDP_PTR_HWHEEL 0x0400
#define RDP_PTR_WHEEL 0x0200
#define RDP_PTR_MOVE 0x0800
#define RDP_PTR_DOWN 0x8000
#define RDP_PTR_BUTTON1 0x1000
#define RDP_PTR_BUTTON2 0x2000
#define RDP_PTR_BUTTON3 0x4000
#define RDP_PTR_XBUTTON1 0x0001
#define RDP_PTR_XBUTTON2 0x0002

/* Used only by the dedicated Wine input thread, including reset on exit. */
static BYTE scan_keys[512], unicode_keys[65536 / 8];
static BOOL pause_down;
static unsigned int buttons;

static BOOL inject(INPUT *input)
{
    HWND desktop = NtUserGetDesktopWindow();
    NTSTATUS status;

    /* The Unix user-driver entry point returns an NTSTATUS despite the
     * legacy BOOL inline wrapper. Force immediate mouse delivery. */
    if (input->type == INPUT_MOUSE) input->mi.dwFlags |= MOUSEEVENTF_MOVE_NOCOALESCE;
    status = NtUserSendHardwareInput(desktop, SEND_HWMSG_DESKTOP, input, 0);
    if (status == STATUS_SUCCESS) return TRUE;
    WARN("Wine rejected RDP input event type %u, desktop %p, status %#x\n",
         input->type, desktop, (unsigned int)status);
    return FALSE;
}

static BOOL key_event(WORD scan, WORD vkey, DWORD flags)
{
    INPUT input = {0};
    input.type = INPUT_KEYBOARD;
    input.ki.wScan = scan;
    input.ki.wVk = vkey;
    input.ki.dwFlags = flags;
    return inject(&input);
}

static void scan_event(unsigned int code, BOOL extended, BOOL release)
{
    unsigned int index = code | (extended ? 256 : 0);
    DWORD flags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0);

    if (!code || code > 255) return;
    if (release) flags |= KEYEVENTF_KEYUP;
    if (key_event(code, 0, flags)) scan_keys[index] = !release;
}

static void unicode_event(WORD code, BOOL release)
{
    BYTE mask = 1u << (code & 7);

    if (key_event(code, 0, KEYEVENTF_UNICODE | (release ? KEYEVENTF_KEYUP : 0)))
    {
        if (release) unicode_keys[code / 8] &= ~mask;
        else unicode_keys[code / 8] |= mask;
    }
}

static BOOL mouse_button(unsigned int button, BOOL down)
{
    static const DWORD down_flags[] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN,
                                      MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
    static const DWORD up_flags[] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP,
                                    MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
    INPUT input = {0};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = down ? down_flags[button] : up_flags[button];
    if (button >= 3) input.mi.mouseData = button == 3 ? XBUTTON1 : XBUTTON2;
    if (!inject(&input)) return FALSE;
    if (down) buttons |= 1u << button;
    else buttons &= ~(1u << button);
    TRACE("RDP mouse button %u %s, held mask %#x\n", button, down ? "down" : "up", buttons);
    return TRUE;
}

void rdp_release_input(void)
{
    unsigned int i, bit;

    TRACE("RDP input reset, held buttons %#x\n", buttons);
    for (i = 0; i < ARRAY_SIZE(scan_keys); ++i)
        if (scan_keys[i]) scan_event(i & 255, i >= 256, TRUE);
    for (i = 0; i < ARRAY_SIZE(unicode_keys); ++i)
        if (unicode_keys[i])
            for (bit = 0; bit < 8; ++bit)
                if (unicode_keys[i] & (1 << bit)) unicode_event(i * 8 + bit, TRUE);
    if (pause_down && key_event(0, VK_PAUSE, KEYEVENTF_KEYUP)) pause_down = FALSE;
    for (i = 0; i < 5; ++i)
        if (buttons & (1u << i)) mouse_button(i, FALSE);
}

static void rdp_mouse_event(const struct rdp_input_event *event, UINT width, UINT height)
{
    INPUT input = {0};
    UINT x, y;
    unsigned int flags = event->flags;
    BOOL down = !!(flags & RDP_PTR_DOWN);

    input.type = INPUT_MOUSE;
    if (event->kind == RDP_INPUT_MOUSE && (flags & (RDP_PTR_WHEEL | RDP_PTR_HWHEEL)))
    {
        /* The wheel low nine bits form a signed value. Wheel events do
         * not carry a meaningful new pointer position. */
        int delta = flags & 0x1ff;
        if (delta & 0x100) delta -= 0x200;
        input.mi.dwFlags = flags & RDP_PTR_HWHEEL ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
        input.mi.mouseData = delta;
        inject(&input);
        return;
    }

    if (!width || !height) return;
    x = min(event->x, width - 1);
    y = min(event->y, height - 1);
    /* Native driver input uses raw desktop pixels, not the normalized
     * coordinates expected by the application's SendInput API. */
    input.mi.dx = x;
    input.mi.dy = y;
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    if (!inject(&input)) return;
    if (event->kind == RDP_INPUT_EXT_MOUSE)
    {
        if (flags & RDP_PTR_XBUTTON1) mouse_button(3, down);
        if (flags & RDP_PTR_XBUTTON2) mouse_button(4, down);
    }
    else
    {
        if (flags & RDP_PTR_BUTTON1) mouse_button(0, down);
        if (flags & RDP_PTR_BUTTON2) mouse_button(1, down);
        if (flags & RDP_PTR_BUTTON3) mouse_button(2, down);
    }
}

static void synchronize_keys(unsigned int flags)
{
    static const WORD keys[] = {VK_SCROLL, VK_NUMLOCK, VK_CAPITAL, VK_KANA};
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(keys); ++i)
        if (!!(NtUserGetKeyState(keys[i]) & 1) != !!(flags & (1u << i)))
        {
            if (key_event(0, keys[i], 0)) key_event(0, keys[i], KEYEVENTF_KEYUP);
        }
}

void rdp_dispatch_input(const struct rdp_input_event *event, UINT width, UINT height)
{
    BOOL release = !!(event->flags & RDP_KEY_RELEASE);

    switch (event->kind)
    {
    case RDP_INPUT_RESET:
        rdp_release_input();
        break;
    case RDP_INPUT_SCAN:
        if (event->flags & RDP_KEY_EXTENDED1)
        {
            /* Pause uses the E1 prefix, which SendInput cannot express as
             * an ordinary extended scancode. Ignore unsupported E1 keys. */
            if (event->code == 0x1d || event->code == 0x45)
                if (key_event(0, VK_PAUSE, release ? KEYEVENTF_KEYUP : 0)) pause_down = !release;
        }
        else scan_event(event->code, !!(event->flags & RDP_KEY_EXTENDED), release);
        break;
    case RDP_INPUT_UNICODE:
        unicode_event(event->code, release);
        break;
    case RDP_INPUT_MOUSE:
    case RDP_INPUT_EXT_MOUSE:
        rdp_mouse_event(event, width, height);
        break;
    case RDP_INPUT_SYNC:
        synchronize_keys(event->flags);
        break;
    }
}
