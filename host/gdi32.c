// gdi32 and the user32 DC/colour functions, as documented by Microsoft. One display: the desktop of
// rn_screen_w x rn_screen_h, 32 bits per pixel, 96 DPI, Windows XP classic colours.
// Handles: DCs 0x50000 + slot, system colour brushes 0x60000 + index.
#include "host.h"

#define DC_BASE 0x50000u
#define NDC 64
static struct { int used; uint32_t hwnd; } dcs[NDC];

static uint32_t GetDC_(Ctx *c) {
    for (uint32_t k = 0; k < NDC; k++)
        if (!dcs[k].used) { dcs[k].used = 1; dcs[k].hwnd = ARG(0); return DC_BASE + k; }
    rn_halt(c, "GetDC: no free DC");
    return 0;
}
static uint32_t ReleaseDC_(Ctx *c) {
    uint32_t k = ARG(1) - DC_BASE;
    if (k >= NDC || !dcs[k].used) return 0;
    dcs[k].used = 0;
    return 1;
}
// GetDeviceCaps(hdc, index) of the display.
static uint32_t GetDeviceCaps_(Ctx *c) {
    switch (ARG(1)) {
    case 0: return 0x400;                       // DRIVERVERSION
    case 2: return 1;                           // TECHNOLOGY: DT_RASDISPLAY
    case 4: return rn_screen_w * 254 / 960;     // HORZSIZE (mm at 96 DPI)
    case 6: return rn_screen_h * 254 / 960;     // VERTSIZE
    case 8: return rn_screen_w;                 // HORZRES
    case 10: return rn_screen_h;                // VERTRES
    case 12: return 32;                         // BITSPIXEL
    case 14: return 1;                          // PLANES
    case 24: return 0xffffffffu;                // NUMCOLORS: more than 256 colours
    case 38: return 0x7e99;                     // RASTERCAPS: bitblt, bitmap64, dibs, stretch, no palette
    case 88: case 90: return 96;                // LOGPIXELSX, LOGPIXELSY
    case 104: case 106: return 0;               // SIZEPALETTE, NUMRESERVED
    case 108: return 24;                        // COLORRES
    case 116: return 60;                        // VREFRESH
    case 117: return rn_screen_h;               // DESKTOPVERTRES
    case 118: return rn_screen_w;               // DESKTOPHORZRES
    }
    rn_halt(c, "GetDeviceCaps(%u)", ARG(1));
    return 0;
}

// Windows XP "Windows Classic" scheme, COLOR_SCROLLBAR (0) .. COLOR_MENUBAR (30), as 0x00bbggrr.
static const uint32_t sys_colors[31] = {
    0xc8d0d4, 0xa56e3a, 0x6a240a, 0x808080, 0xc8d0d4, 0xffffff, 0x000000, 0x000000, 0x000000, 0xffffff,
    0xc8d0d4, 0xc8d0d4, 0x808080, 0x6a240a, 0xffffff, 0xc8d0d4, 0x808080, 0x808080, 0x000000, 0xc8d0d4,
    0xffffff, 0x404040, 0xc8d0d4, 0x000000, 0xe1ffff, 0xb5b5b5, 0x800000, 0xf0caa6, 0xc0c0c0, 0x6a240a,
    0xc8d0d4,
};
static uint32_t GetSysColor_(Ctx *c) { return ARG(0) < 31 ? sys_colors[ARG(0)] : 0; }
static uint32_t GetSysColorBrush_(Ctx *c) { return ARG(0) < 31 ? 0x60000u + ARG(0) : 0; }

// GetStockObject(index): stock objects WHITE_BRUSH (0) .. DC_PEN (19) are handles 0x70000 + index.
static uint32_t GetStockObject_(Ctx *c) { return ARG(0) <= 19 && ARG(0) != 9 ? 0x70000u + ARG(0) : 0; }

// Bitmaps 0x71000 + slot: a device-independent bitmap whose BITMAPINFOHEADER lives in guest memory (LoadBitmapA:
// the module's RT_BITMAP resource). Memory DCs from CreateCompatibleDC take DC slots too.
#define BMP_BASE 0x71000u
#define NBMP 16
static uint32_t bmps[NBMP];   // guest address of the BITMAPINFOHEADER, 0 = free
static uint32_t LoadBitmapA_(Ctx *c) {
    uint32_t r = find_resource(c, ARG(0), ARG(1), 2, 0);              // RT_BITMAP
    if (!r) return 0;
    for (uint32_t k = 0; k < NBMP; k++)
        if (!bmps[k]) { bmps[k] = ARG(0) + ld(c, r, 4); return BMP_BASE + k; }
    rn_halt(c, "LoadBitmapA: no free bitmap slot");
    return 0;
}
// GetObjectA(h, size, out): BITMAP {bmType 0, width, height, widthBytes (WORD-aligned), planes, bitsPixel, bits NULL}.
static uint32_t GetObjectA_(Ctx *c) {
    uint32_t k = ARG(0) - BMP_BASE, n = ARG(1), out = ARG(2);
    if (k >= NBMP || !bmps[k]) rn_halt(c, "GetObjectA(%08x): not a bitmap", ARG(0));
    if (!out) return 24;
    if (n < 24) return 0;
    uint32_t bi = bmps[k], w = ld(c, bi + 4, 4), h = ld(c, bi + 8, 4), bpp = ld(c, bi + 14, 2);
    if ((int32_t)h < 0) h = -h;
    st(c, out, 0, 4); st(c, out + 4, w, 4); st(c, out + 8, h, 4); st(c, out + 12, (w * bpp + 15) / 16 * 2, 4);
    st(c, out + 16, 1, 2); st(c, out + 18, bpp, 2); st(c, out + 20, 0, 4);
    return 24;
}
static uint32_t CreateCompatibleDC_(Ctx *c) {
    for (uint32_t k = 0; k < NDC; k++)
        if (!dcs[k].used) { dcs[k].used = 1; dcs[k].hwnd = 0; return DC_BASE + k; }
    rn_halt(c, "CreateCompatibleDC: no free DC");
    return 0;
}
// CreateDCA(driver, device, output, init): the display driver, whatever name the caller asks for (the port's driver is
// the one it renders with), so the DC is the display DC a compatible DC is made from.
static uint32_t CreateDCA_(Ctx *c) { (void)c; return CreateCompatibleDC_(c); }
// ExtEscape(hdc, escape, cbIn, in, cbOut, out): no device escape is supported, which is what the driver returns for a
// private escape it does not implement (0 bytes written).
static uint32_t ExtEscape_(Ctx *c) { (void)c; return 0; }
static uint32_t DeleteDC_(Ctx *c) {
    uint32_t k = ARG(0) - DC_BASE;
    if (k >= NDC || !dcs[k].used) return 0;
    dcs[k].used = 0;
    return 1;
}
// SelectObject returns the previous object of that kind; the first selection answers the DC's default bitmap.
static uint32_t SelectObject_(Ctx *c) { (void)c; return 0x70000u + 18; }

// BitBlt(dst, x, y, w, h, src, sx, sy, rop). The host keeps no GDI pixels (only D3D presents), so the copy is
// accepted and not drawn: the splash bitmap is not shown. Logged once so the gap stays visible.
static uint32_t BitBlt_(Ctx *c) {
    static int said;
    if (ARG(0) - DC_BASE >= NDC) { set_error(c, 6); return 0; }
    if (!said++) fprintf(stderr, "BitBlt %ux%u rop %08x: not drawn (no GDI surface)\n", ARG(3), ARG(4), ARG(8));
    return 1;
}

#define U(name, n) {"user32.dll", #name, n, name##_}
#define GD(name, n) {"gdi32.dll", #name, n, name##_}
const Api gdi32_apis[] = {
    U(GetDC, 1), {"user32.dll", "GetWindowDC", 1, GetDC_}, U(ReleaseDC, 2), U(GetSysColor, 1), U(GetSysColorBrush, 1),
    GD(GetDeviceCaps, 2), GD(GetStockObject, 1), GD(GetObjectA, 3), GD(CreateCompatibleDC, 1), GD(DeleteDC, 1),
    GD(CreateDCA, 4), GD(ExtEscape, 6),
    GD(SelectObject, 2), GD(BitBlt, 9), U(LoadBitmapA, 2),
};
const int gdi32_api_count = sizeof gdi32_apis / sizeof gdi32_apis[0];
