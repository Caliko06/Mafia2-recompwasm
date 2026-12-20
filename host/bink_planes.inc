// OD-ad55ec64-1800d5c0 (binkw32.dll), OD-16c79a3b-18de72f (game allocation).
// Each plane has its own allocation flag, guest pointer and byte pitch.
static uint32_t BinkGetFrameBuffersInfo_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    uint32_t p = ARG(1);
    if (!m || !p) return 0;
    uint32_t count = m->frames == 1 ? 1 : 2;
    st(c, p, count, 4);
    st(c, p + 4, (m->w + 7) & ~7u, 4);
    st(c, p + 8, (m->h + 7) & ~7u, 4);
    st(c, p + 12, ((m->w + 1) / 2 + 7) & ~7u, 4);
    st(c, p + 16, ((m->h + 1) / 2 + 7) & ~7u, 4);
    st(c, p + 20, 0, 4);
    uint32_t alpha = (ld(c, m->guest + B_OPENFLAGS, 4) >> 20) & 1;
    for (uint32_t i = 0; i < count * 4; i++) {
        uint32_t plane = p + 24 + i * 12;
        st(c, plane, i % 4 == 3 ? alpha : 1, 4);
        st(c, plane + 4, 0, 4);
        st(c, plane + 8, 0, 4);
    }
    return 0;
}

static uint32_t BinkRegisterFrameBuffers_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (m) m->frame_buffers = ARG(1);
    return 0;
}

static void copy_plane(Ctx *c, uint32_t plane, const plm_plane_t *src, uint32_t w, uint32_t h) {
    uint32_t addr = ld(c, plane + 4, 4), pitch = ld(c, plane + 8, 4);
    if (!addr || pitch < w || addr + (uint64_t)pitch * h > c->memsz) {
        rn_halt(c, "Bink invalid plane %08x pitch %u", addr, pitch);
        return;
    }
    uint32_t cw = w < src->width ? w : src->width;
    uint32_t ch = h < src->height ? h : src->height;
    if (pitch == cw && src->width == cw && ch == h) {
        memcpy(c->mem + addr, src->data, (size_t)cw * ch);
        return;
    }
    for (uint32_t y = 0; y < ch; y++)
        memcpy(c->mem + addr + y * pitch, src->data + y * src->width, cw);
}
