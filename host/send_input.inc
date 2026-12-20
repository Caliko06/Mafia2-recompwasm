// OD-16c79a3b-ac7050: the idle timer sends one relative MOUSEEVENTF_MOVE at 0xac70a7.
// Keep injected input inside the guest desktop, including a zero-displacement move.
static uint32_t SendInput_(Ctx *c) {
    uint32_t count = ARG(0), p = ARG(1);
    if (!p || ARG(2) != 28) return 0;
    for (uint32_t i = 0; i < count; ++i, p += 28) {
        if (ld(c, p, 4) != 0 || ld(c, p + 16, 4) != 1) {
            rn_halt(c, "SendInput unsupported type %u flags %08x", ld(c,p,4), ld(c,p+16,4));
            return i;
        }
        int32_t dx = ld(c, p + 4, 4), dy = ld(c, p + 8, 4);
        if (cursor_x < 0) { cursor_x = DESK_W / 2; cursor_y = DESK_H / 2; }
        int64_t x = (int64_t)cursor_x + dx, y = (int64_t)cursor_y + dy;
        cursor_x = x < 0 ? 0 : x >= DESK_W ? DESK_W - 1 : x;
        cursor_y = y < 0 ? 0 : y >= DESK_H ? DESK_H - 1 : y;
        if (dx || dy) dinput8_motion(dx, dy, 0);
        if (focus) post(focus, 0x200, 0, cursor_x | ((uint32_t)cursor_y << 16));
    }
    return count;
}
