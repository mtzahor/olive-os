#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <olive/types.h>
#include "hid_parse.h"
#include "pointer.h"
#include "time/timer.h"

static u64 g_fake_ns = 1000000ULL;

void input_push_rel(i32 dx, i32 dy, i32 wheel, u32 buttons) {
    (void)dx; (void)dy; (void)wheel; (void)buttons;
}
void input_push_abs(i32 x, i32 y, u32 buttons) {
    (void)x; (void)y; (void)buttons;
}
void input_screen_size(u32 *w, u32 *h) {
    if (w) *w = 1920;
    if (h) *h = 1080;
}
void input_event_counts(u64 *moves, u64 *scrolls, u64 *btns) {
    if (moves) *moves = 0;
    if (scrolls) *scrolls = 0;
    if (btns) *btns = 0;
}
void input_init(u32 w, u32 h) { (void)w; (void)h; }
u64 timer_now_ns(void) {
    g_fake_ns += 8000000ULL;
    return g_fake_ns;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    /* Split input: first chunk = HID descriptor, remainder = pointer report stream */
    size_t desc_len = (size_t)data[0] * 2;
    if (desc_len > size - 1) desc_len = size - 1;
    const u8 *desc = data + 1;
    const u8 *rep = desc + desc_len;
    size_t rep_len = (size - 1) - desc_len;

    HidPointerState st;
    memset(&st, 0, sizeof(st));
    st.has_alt = hid_parse_descriptor_ex(desc, desc_len, &st.layout, &st.alt_layout);
    if (!st.layout.valid) return 0;

    size_t step = rep_len > 0 ? (size_t)((data[0] & 0x0F) + 4) : 1;
    for (size_t off = 0; off < rep_len; off += step) {
        size_t chunk = (rep_len - off < step) ? (rep_len - off) : step;
        hid_process_pointer_report(&st, rep + off, chunk);
    }
    return 0;
}
