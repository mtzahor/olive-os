#include "kbd.h"
#include "pointer.h"
#include "sync/spinlock.h"
#include "cap/ipc.h"
#include "lib/string.h"

#define KBD_BUF_CAP 128

static Spinlock g_kbd_lock = SPINLOCK_INIT;
static char g_buf[KBD_BUF_CAP];
static u32 g_head = 0;
static u32 g_tail = 0;
static u32 g_count = 0;
static NotifyObj *g_kbd_notify = NULL;

static bool g_shift = false;
static bool g_ctrl = false;
static bool g_alt = false;
static bool g_caps = false;
static bool g_ps2_ext = false;
static u8 g_prev_hid_keys[6];

static const char g_ps2_normal[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=','\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n',
    0,'a','s','d','f','g','h','j','k','l',';','\'','`',
    0,'\\','z','x','c','v','b','n','m',',','.','/',0,
    '*',0,' ',0
};

static const char g_ps2_shift[128] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+','\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n',
    0,'A','S','D','F','G','H','J','K','L',':','"','~',
    0,'|','Z','X','C','V','B','N','M','<','>','?',0,
    '*',0,' ',0
};

void kbd_init(void) {
    spin_init(&g_kbd_lock);
    g_head = g_tail = g_count = 0;
    g_shift = g_ctrl = g_alt = g_caps = false;
    memset(g_prev_hid_keys, 0, sizeof(g_prev_hid_keys));
    g_kbd_notify = notify_create();
}

void kbd_push_char(char c) {
    if (c == 0) return;
    u64 flags = spin_lock_irqsave(&g_kbd_lock);
    if (g_count < KBD_BUF_CAP) {
        g_buf[g_tail] = c;
        g_tail = (g_tail + 1) % KBD_BUF_CAP;
        g_count++;
    }
    spin_unlock_irqrestore(&g_kbd_lock, flags);
    if (g_kbd_notify) notify_signal(g_kbd_notify, 1);
}

bool kbd_try_pop(char *out) {
    u64 flags = spin_lock_irqsave(&g_kbd_lock);
    bool ok = false;
    if (g_count > 0) {
        *out = g_buf[g_head];
        g_head = (g_head + 1) % KBD_BUF_CAP;
        g_count--;
        ok = true;
    }
    spin_unlock_irqrestore(&g_kbd_lock, flags);
    return ok;
}

char kbd_read_blocking(void) {
    char ch = 0;
    while (!kbd_try_pop(&ch)) {
        if (g_kbd_notify) {
            u64 bits = 0;
            if (notify_wait(g_kbd_notify, &bits) != OLIVE_OK) return 0;
        }
    }
    return ch;
}

static u32 current_ps2_mods(void) {
    u32 m = 0;
    if (g_shift) m |= OLIVE_MOD_SHIFT;
    if (g_ctrl)  m |= OLIVE_MOD_CTRL;
    if (g_alt)   m |= OLIVE_MOD_ALT;
    return m;
}

void kbd_ps2_scancode(u8 sc) {
    if (sc == 0xE0) { g_ps2_ext = true; return; }
    if (g_ps2_ext) {
        g_ps2_ext = false;
        if (sc == 0x1D) { g_ctrl = true; return; }
        if (sc == 0x9D) { g_ctrl = false; return; }
        if (sc == 0x38) { g_alt = true; return; }
        if (sc == 0xB8) { g_alt = false; return; }
        if (sc & 0x80) return;
        u32 mods = current_ps2_mods();
        if (sc == 0x48) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('A'); input_push_key(OLIVE_KEY_UP, mods); return; }
        if (sc == 0x50) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('B'); input_push_key(OLIVE_KEY_DOWN, mods); return; }
        if (sc == 0x4B) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('D'); input_push_key(OLIVE_KEY_LEFT, mods); return; }
        if (sc == 0x4D) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('C'); input_push_key(OLIVE_KEY_RIGHT, mods); return; }
        if (sc == 0x47) { input_push_key(OLIVE_KEY_HOME, mods); return; }
        if (sc == 0x4F) { input_push_key(OLIVE_KEY_END, mods); return; }
        if (sc == 0x53) { input_push_key(OLIVE_KEY_DELETE, mods); return; }
        if (sc == 0x49) { input_push_key(OLIVE_KEY_PGUP, mods); return; }
        if (sc == 0x51) { input_push_key(OLIVE_KEY_PGDN, mods); return; }
        if (sc == 0x1C) { kbd_push_char('\n'); input_push_key(OLIVE_KEY_ENTER, mods); return; }
        if (sc == 0x35) { kbd_push_char('/'); input_push_key('/', mods); return; }
        return;
    }
    if (sc == 0x2A || sc == 0x36) { g_shift = true; return; }
    if (sc == 0xAA || sc == 0xB6) { g_shift = false; return; }
    if (sc == 0x1D) { g_ctrl = true; return; }
    if (sc == 0x9D) { g_ctrl = false; return; }
    if (sc == 0x38) { g_alt = true; return; }
    if (sc == 0xB8) { g_alt = false; return; }
    if (sc == 0x3A) { g_caps = !g_caps; return; }
    if (sc & 0x80) return; /* key release */

    char c = g_shift ? g_ps2_shift[sc] : g_ps2_normal[sc];
    if (g_caps && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    else if (g_caps && c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (g_ctrl && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
    if (c) {
        kbd_push_char(c);
        input_push_key((u32)(u8)c, current_ps2_mods());
    }
}

static char hid_usage_to_ascii(u8 usage, bool shift, bool caps) {
    if (usage >= 0x04 && usage <= 0x1D) {
        bool upper = shift ^ caps;
        return (char)((upper ? 'A' : 'a') + (usage - 0x04));
    }
    static const char num_n[] = "1234567890";
    static const char num_s[] = "!@#$%^&*()";
    if (usage >= 0x1E && usage <= 0x27) {
        return shift ? num_s[usage - 0x1E] : num_n[usage - 0x1E];
    }
    switch (usage) {
    case 0x28: return '\n';
    case 0x29: return 27;
    case 0x2A: return '\b';
    case 0x2B: return '\t';
    case 0x2C: return ' ';
    case 0x2D: return shift ? '_' : '-';
    case 0x2E: return shift ? '+' : '=';
    case 0x2F: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    /* USB HID Keypad (numpad) */
    case 0x54: return '/';
    case 0x55: return '*';
    case 0x56: return '-';
    case 0x57: return '+';
    case 0x58: return '\n';
    case 0x59: return '1';
    case 0x5A: return '2';
    case 0x5B: return '3';
    case 0x5C: return '4';
    case 0x5D: return '5';
    case 0x5E: return '6';
    case 0x5F: return '7';
    case 0x60: return '8';
    case 0x61: return '9';
    case 0x62: return '0';
    case 0x63: return '.';
    default:   return 0;
    }
}

void kbd_hid_report(const u8 report[8]) {
    u8 mods = report[0];
    bool shift = (mods & ((1U << 1) | (1U << 5))) != 0;
    bool ctrl  = (mods & ((1U << 0) | (1U << 4))) != 0;
    bool alt   = (mods & ((1U << 2) | (1U << 6))) != 0;
    u32 omods = 0;
    if (shift) omods |= OLIVE_MOD_SHIFT;
    if (ctrl)  omods |= OLIVE_MOD_CTRL;
    if (alt)   omods |= OLIVE_MOD_ALT;

    for (int i = 0; i < 6; i++) {
        u8 code = report[2 + i];
        if (code == 0 || code == 1) continue;
        bool was_down = false;
        for (int j = 0; j < 6; j++) {
            if (g_prev_hid_keys[j] == code) { was_down = true; break; }
        }
        if (was_down) continue;
        if (code == 0x39) { g_caps = !g_caps; continue; }
        if (code == 0x52) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('A'); input_push_key(OLIVE_KEY_UP, omods); continue; }
        if (code == 0x51) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('B'); input_push_key(OLIVE_KEY_DOWN, omods); continue; }
        if (code == 0x50) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('D'); input_push_key(OLIVE_KEY_LEFT, omods); continue; }
        if (code == 0x4F) { kbd_push_char(27); kbd_push_char('['); kbd_push_char('C'); input_push_key(OLIVE_KEY_RIGHT, omods); continue; }
        if (code == 0x4A) { input_push_key(OLIVE_KEY_HOME, omods); continue; }
        if (code == 0x4D) { input_push_key(OLIVE_KEY_END, omods); continue; }
        if (code == 0x4C) { input_push_key(OLIVE_KEY_DELETE, omods); continue; }
        if (code == 0x4B) { input_push_key(OLIVE_KEY_PGUP, omods); continue; }
        if (code == 0x4E) { input_push_key(OLIVE_KEY_PGDN, omods); continue; }
        char c = hid_usage_to_ascii(code, shift, g_caps);
        if (ctrl && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
        if (c) {
            kbd_push_char(c);
            input_push_key((u32)(u8)c, omods);
        }
    }
    memcpy(g_prev_hid_keys, report + 2, 6);
}
