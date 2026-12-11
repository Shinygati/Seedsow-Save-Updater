#include "gui.h"
#include "gui_font.h"
#include "config.h"
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <math.h>


#define W 1280
#define H 720
#define RGB(r, g, b) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | 0xff000000u)

static const u32 C_BG = RGB(13, 19, 30), C_PANEL = RGB(23, 33, 49), C_PANEL2 = RGB(33, 47, 68);
static const u32 C_ACCENT = RGB(94, 204, 188), C_TEXT = RGB(240, 245, 250), C_MUTED = RGB(148, 166, 186);
static const u32 C_DIM = RGB(64, 80, 102), C_RED = RGB(236, 98, 98), C_GOLD = RGB(236, 190, 92);

static const char *step_names[GUI_STEP_COUNT] = {
    "Find Seedsow saves", "Download GitLab release", "Fetch Artemis release",
    "", "", "Write and commit save"};
static Framebuffer fb;
static PadState pad;
static int ready, console;
static u32 *px, stride;
static GuiStepState states[GUI_STEP_COUNT];
static char detail_text[256];
static int current_step = -1;
static size_t dl_now, dl_total;
static int dl_shown = -1;
static int cancelled;

/* ---------- drawing primitives ---------- */

static inline void blend(int x, int y, u32 c, int a) {
    if ((unsigned)x >= W || (unsigned)y >= H || a <= 0) return;
    u32 *d = &px[y * stride + x];
    if (a >= 255) { *d = c; return; }
    u32 o = *d;
    int r = ((o & 255) * (255 - a) + (c & 255) * a) / 255;
    int g = (((o >> 8) & 255) * (255 - a) + ((c >> 8) & 255) * a) / 255;
    int b = (((o >> 16) & 255) * (255 - a) + ((c >> 16) & 255) * a) / 255;
    *d = RGB(r, g, b);
}

static void fill(int x, int y, int w, int h, u32 c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    for (int j = 0; j < h; j++) {
        u32 *row = &px[(y + j) * stride + x];
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void shade(int alpha) {
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) blend(x, y, RGB(0, 0, 0), alpha);
}

static void round_rect(int x, int y, int w, int h, int r, u32 c) {
    for (int j = 0; j < h; j++) {
        if (j >= r && j < h - r) { fill(x, y + j, w, 1, c); continue; }
        float py = j + 0.5f;
        float cy = py < r ? r : (py > h - r ? h - r : py);
        for (int i = 0; i < w; i++) {
            float pxf = i + 0.5f;
            float cx = pxf < r ? r : (pxf > w - r ? w - r : pxf);
            float dx = pxf - cx, dy = py - cy;
            if (dx == 0 && dy == 0) { blend(x + i, y + j, c, 255); continue; }
            float cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
            if (cov > 0) blend(x + i, y + j, c, cov >= 1 ? 255 : (int)(cov * 255));
        }
    }
}

static void circle(int cx, int cy, int r, u32 c) { round_rect(cx - r, cy - r, r * 2, r * 2, r, c); }

static void line(float x0, float y0, float x1, float y1, float thick, u32 c) {
    int minx = (int)fminf(x0, x1) - (int)thick, maxx = (int)fmaxf(x0, x1) + (int)thick;
    int miny = (int)fminf(y0, y1) - (int)thick, maxy = (int)fmaxf(y0, y1) + (int)thick;
    float vx = x1 - x0, vy = y1 - y0, len2 = vx * vx + vy * vy;
    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++) {
            float qx = x + 0.5f - x0, qy = y + 0.5f - y0;
            float t = len2 > 0 ? (qx * vx + qy * vy) / len2 : 0;
            t = t < 0 ? 0 : (t > 1 ? 1 : t);
            float dx = qx - t * vx, dy = qy - t * vy;
            float cov = thick / 2 - sqrtf(dx * dx + dy * dy) + 0.5f;
            if (cov > 0) blend(x, y, c, cov >= 1 ? 255 : (int)(cov * 255));
        }
}

static void check_mark(int cx, int cy, int s, float t, u32 c) {
    line(cx - s, cy, cx - s / 3, cy + s * 2 / 3, t, c);
    line(cx - s / 3, cy + s * 2 / 3, cx + s, cy - s * 2 / 3, t, c);
}

static void cross_mark(int cx, int cy, int s, float t, u32 c) {
    line(cx - s, cy - s, cx + s, cy + s, t, c);
    line(cx - s, cy + s, cx + s, cy - s, t, c);
}

/* ---------- text ---------- */

static const GuiGlyph *glyph(const GuiFont *f, unsigned ch) {
    if (ch < 32 || ch > 126) ch = ' ';  /* unknown/multi-byte -> blank */
    return &f->glyphs[ch - 32];
}

static int text_width(const GuiFont *f, const char *s, size_t n) {
    int w = 0;
    for (size_t k = 0; k < n && s[k]; k++) {
        unsigned ch = (unsigned char)s[k];
        if (ch >= 0x80 && ch < 0xC0) continue;
        w += glyph(f, ch)->advance;
    }
    return w;
}

static int text_n(const GuiFont *f, int x, int baseline, const char *s, size_t n, u32 c) {
    for (size_t k = 0; k < n && s[k]; k++) {
        unsigned ch = (unsigned char)s[k];
        if (ch >= 0x80 && ch < 0xC0) continue;
        const GuiGlyph *g = glyph(f, ch);
        const unsigned char *b = f->bitmap + g->offset;
        for (int j = 0; j < g->h; j++)
            for (int i = 0; i < g->w; i++) blend(x + g->left + i, baseline + g->top + j, c, b[j * g->w + i]);
        x += g->advance;
    }
    return x;
}

static int text(const GuiFont *f, int x, int baseline, const char *s, u32 c) { return text_n(f, x, baseline, s, (size_t)-1, c); }

static void text_center(const GuiFont *f, int cx, int baseline, const char *s, u32 c) {
    text(f, cx - text_width(f, s, (size_t)-1) / 2, baseline, s, c);
}

static int wrap(const GuiFont *f, int x, int baseline, int maxw, int lh, const char *s, u32 c, int center) {
    while (*s) {
        size_t fit = 0, last_space = 0, k = 0;
        while (s[k]) {
            if (s[k] == '\n') break;
            if (s[k] == ' ') last_space = k;
            if (text_width(f, s, k + 1) > maxw) break;
            k++;
            fit = k;
        }
        size_t n = (s[k] && s[k] != '\n' && last_space) ? last_space : fit;
        if (s[k] == '\n' && !fit) { s++; baseline += lh; continue; }
        if (!n) n = 1;
        if (center) text_n(f, x + (maxw - text_width(f, s, n)) / 2, baseline, s, n, c);
        else text_n(f, x, baseline, s, n, c);
        s += n;
        while (*s == ' ') s++;
        if (*s == '\n') s++;
        baseline += lh;
    }
    return baseline;
}

/* ---------- shared chrome ---------- */

static int begin(void) {
    u32 stride_bytes = 0;
    px = framebufferBegin(&fb, &stride_bytes);
    if (!px) return 0;
    stride = stride_bytes / 4;
    fill(0, 0, W, H, C_BG);
    fill(0, 0, W, 92, C_PANEL);
    fill(0, 92, W, 3, C_ACCENT);
    circle(66, 46, 22, C_ACCENT);
    circle(76, 38, 17, C_PANEL);
    text(&font_title, 104, 62, "Seedsow Save Updater", C_TEXT);
    const char *sub = "Save by " SAVE_CREDIT "  -  " SAVE_CREDIT_REPO;
    text(&font_small, W - 48 - text_width(&font_small, sub, (size_t)-1), 56, sub, C_MUTED);
    fill(0, H - 62, W, 62, C_PANEL);
    return 1;
}

static void end(void) { framebufferEnd(&fb); }

static int hint(int x, const char *button, const char *label) {
    circle(x + 17, H - 31, 17, C_TEXT);
    text_center(&font_bold, x + 17, H - 21, button, C_PANEL);
    return text(&font_body, x + 44, H - 21, label, C_TEXT) + 40;
}

/* ---------- progress screen ---------- */

static void draw_progress(void) {
    if (!begin()) return;
    round_rect(48, 124, 560, 500, 20, C_PANEL);
    text(&font_small, 80, 168, "PROGRESS", C_MUTED);
    for (int i = 0; i < GUI_STEP_COUNT; i++) {
        if (!step_names[i][0]) continue;
        int y = 230 + i * 64, cx = 100;
        u32 label_color = C_MUTED;
        switch (states[i]) {
        case GUI_PENDING: circle(cx, y - 9, 16, C_DIM); circle(cx, y - 9, 13, C_PANEL); break;
        case GUI_ACTIVE:
            circle(cx, y - 9, 16, C_ACCENT); circle(cx, y - 9, 12, C_PANEL); circle(cx, y - 9, 7, C_ACCENT);
            label_color = C_TEXT; break;
        case GUI_DONE: circle(cx, y - 9, 16, C_ACCENT); check_mark(cx, y - 9, 8, 3.5f, C_PANEL); label_color = C_TEXT; break;
        case GUI_FAILED: circle(cx, y - 9, 16, C_RED); cross_mark(cx, y - 9, 6, 3.5f, C_PANEL); label_color = C_RED; break;
        }
        if (i + 1 < GUI_STEP_COUNT) fill(cx - 1, y + 9, 3, 28, states[i] == GUI_DONE ? C_ACCENT : C_DIM);
        text(states[i] == GUI_ACTIVE ? &font_bold : &font_body, 136, y, step_names[i], label_color);
    }

    round_rect(640, 124, 592, 500, 20, C_PANEL);
    const char *heading = current_step >= 0 ? step_names[current_step] : "Starting";
    text(&font_small, 672, 168, current_step >= 0 && states[current_step] == GUI_FAILED ? "FAILED" : "NOW", C_MUTED);
    const GuiFont *hf = text_width(&font_title, heading, (size_t)-1) <= 528 ? &font_title : &font_bold;
    text(hf, 672, 226, heading, current_step >= 0 && states[current_step] == GUI_FAILED ? C_RED : C_TEXT);
    int y = wrap(&font_body, 672, 282, 528, 38, detail_text, C_MUTED, 0);

    if (current_step == GUI_STEP_DOWNLOAD && states[GUI_STEP_DOWNLOAD] == GUI_ACTIVE && (dl_now || dl_total)) {
        y += 24;
        round_rect(672, y, 528, 18, 9, C_PANEL2);
        if (dl_total) {
            int w = (int)(528.0 * dl_now / dl_total);
            if (w > 528) w = 528;
            if (w >= 18) round_rect(672, y, w, 18, 9, C_ACCENT);
        }
        char line_text[96];
        if (dl_total) snprintf(line_text, sizeof(line_text), "%u%%   %.1f of %.1f KB", (unsigned)(100.0 * dl_now / dl_total), dl_now / 1024.0, dl_total / 1024.0);
        else snprintf(line_text, sizeof(line_text), "%.1f KB received", dl_now / 1024.0);
        text(&font_small, 672, y + 52, line_text, C_TEXT);
    }
    if (current_step == GUI_STEP_INSTALL)
        text(&font_small, 48, H - 24, "Finishing file writes. Please wait.", C_MUTED);
    else hint(48, "B", "Main menu");
    end();
}

/* ---------- menu screen ---------- */

static void draw_menu(int selected) {
    if (!begin()) return;
    text(&font_title, 64, 150, "What would you like to do?", C_TEXT);

    static const char *titles[] = {"Update save", "Update kaiHEN", "Exit"};
    static const char *descs[]  = {
        "Download the latest Lua modules from GitLab and write them to an existing Seedsow save.",
        "Download the latest kaiHEN release from GitHub and extract it to the SD card.",
        "Return to the homebrew launcher."
    };
    static const u32 accents[] = {0 /*C_ACCENT*/, 0 /*C_ACCENT*/, 0 /*C_DIM*/};
    (void)accents;
    for (int i = 0; i < 3; i++) {
        int y = 206 + i * 130;

        u32 ring_col = C_ACCENT;
        if (i == selected) round_rect(60, y - 4, 1160, 112, 18, ring_col);
        round_rect(64, y, 1152, 104, 15, i == selected ? C_PANEL2 : C_PANEL);
        int title_y = y + 30;
        text(&font_bold, 80, title_y, titles[i], C_TEXT);
        wrap(&font_body, 80, y + 62, 1060, 32, descs[i], C_MUTED, 0);
    }
    hint(48, "A", "Select");
    hint(200, "+", "Exit");
    end();
}

/* ---------- ask screen (yes/no) ---------- */

static void draw_ask(const char *question, const char *detail,
                     const char *yes_label, const char *no_label, int focused_yes) {
    if (!begin()) return;
    shade(170);
    round_rect(286, 150, 708, 440, 24, C_ACCENT);
    round_rect(289, 153, 702, 434, 22, C_PANEL);
    circle(354, 230, 28, C_GOLD);
    fill(351, 212, 6, 24, C_PANEL);
    circle(354, 245, 4, C_PANEL);
    wrap(&font_title, 320, 290, 640, 42, question, C_TEXT, 1);
    if (detail && *detail) wrap(&font_body, 320, 356, 640, 36, detail, C_MUTED, 1);
    round_rect(340, 494, 280, 56, 28, focused_yes ? C_ACCENT : C_PANEL2);
    text_center(&font_bold, 480, 532, yes_label, focused_yes ? C_PANEL : C_TEXT);
    round_rect(660, 494, 280, 56, 28, focused_yes ? C_PANEL2 : C_ACCENT);
    text_center(&font_bold, 800, 532, no_label, focused_yes ? C_TEXT : C_PANEL);
    hint(48, "B", "Main menu");
    end();
}

/* ---------- console fallback ---------- */

static void con_wait(void) {
    padUpdate(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_A) break;
        consoleUpdate(NULL);
    }
}

/* ---------- public API ---------- */

int gui_init(void) {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    padUpdate(&pad);
    if (R_SUCCEEDED(framebufferCreate(&fb, nwindowGetDefault(), W, H, PIXEL_FORMAT_RGBA_8888, 2))) {
        if (R_SUCCEEDED(framebufferMakeLinear(&fb))) {
            ready = 1;
            return 0;
        }
        framebufferClose(&fb);
    }
    consoleInit(NULL);
    console = 1;
    puts("Seedsow Save Updater (text mode)\n");
    return -1;
}

void gui_close(void) {
    if (ready) framebufferClose(&fb);
    if (console) consoleExit(NULL);
    ready = console = 0;
}

void gui_set_steps(const char *const names[GUI_STEP_COUNT]) {
    for (int i = 0; i < GUI_STEP_COUNT; i++) step_names[i] = names[i];
    for (int i = 0; i < GUI_STEP_COUNT; i++) states[i] = GUI_PENDING;
    current_step = -1; dl_now = dl_total = 0; dl_shown = -1;
    cancelled = 0;
    detail_text[0] = '\0';
}

int gui_menu(void) {
    if (console) {
        puts("Up/Down selects, A opens, + exits.");
        int selected = 0;
        padUpdate(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            u64 d = padGetButtonsDown(&pad);
            if (d & HidNpadButton_Plus) return -1;
            if (d & (HidNpadButton_Down | HidNpadButton_StickLDown)) selected = (selected + 1) % 3;
            if (d & (HidNpadButton_Up | HidNpadButton_StickLUp)) selected = (selected + 2) % 3;
            if (d & HidNpadButton_A) return selected == 2 ? -1 : selected;
            printf("\rSelected: %s      ", selected == 0 ? "Update save" : selected == 1 ? "Update kaiHEN" : "Exit");
            consoleUpdate(NULL);
        }
        return -1;
    }
    for (int i = 0; i < 4; i++) { padUpdate(&pad); svcSleepThread(16000000); }
    draw_menu(0);

    int selected = 0;
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (down & HidNpadButton_Plus) return -1;
        if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) { selected = (selected + 1) % 3; }
        if (down & (HidNpadButton_Up   | HidNpadButton_StickLUp))   { selected = (selected + 2) % 3; }
        if (down & HidNpadButton_A) { draw_menu(selected); svcSleepThread(8000000); return (selected == 2) ? -1 : selected; }
        draw_menu(selected);
        svcSleepThread(16000000);
    }
    return -1;
}

int gui_ask(const char *question, const char *detail, const char *yes_label, const char *no_label) {
    if (console) {
        printf("\n%s\n%s\nLeft/Right selects, A confirms, B returns to main menu.\n", question, detail ? detail : "");
        int focused_yes = 0;
        padUpdate(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            u64 d = padGetButtonsDown(&pad);
            if (d & HidNpadButton_B) return -1;
            if (d & (HidNpadButton_Left | HidNpadButton_Right | HidNpadButton_StickLLeft | HidNpadButton_StickLRight)) focused_yes ^= 1;
            if (d & HidNpadButton_A) return focused_yes;
            consoleUpdate(NULL);
        }
        return -1;
    }
    padUpdate(&pad);
    int focused_yes = 0; /* default: No */
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (down & HidNpadButton_B) return -1;
        if (down & (HidNpadButton_Left  | HidNpadButton_Right |
                    HidNpadButton_StickLLeft | HidNpadButton_StickLRight)) focused_yes ^= 1;
        if (down & HidNpadButton_A) return focused_yes;
        draw_ask(question, detail, yes_label, no_label, focused_yes);
        svcSleepThread(16000000);
    }
    return -1;
}

int gui_poll_cancel(void) {
    padUpdate(&pad);
    if (padGetButtonsDown(&pad) & HidNpadButton_B) cancelled = 1;
    return cancelled;
}

int gui_cancelled(void) { return cancelled; }

void gui_step(int step, GuiStepState state, const char *detail) {
    if (step < 0 || step >= GUI_STEP_COUNT) return;
    states[step] = state;
    current_step = step;
    snprintf(detail_text, sizeof(detail_text), "%s", detail ? detail : "");
    dl_now = dl_total = 0; dl_shown = -1;
    if (ready) draw_progress();
    else if (console) {
        static const char *tag[] = {"    ", "... ", " ok ", "FAIL"};
        printf("[%s] %s%s%s\n", tag[state], step_names[step], detail && *detail ? ": " : "", detail ? detail : "");
        consoleUpdate(NULL);
    }
}

void gui_download(size_t now, size_t total) {
    dl_now = now; dl_total = total;
    int mark = total ? (int)(100.0 * now / total) : (int)(now / 65536);
    if (mark == dl_shown) return;
    dl_shown = mark;
    if (ready) draw_progress();
}

static void draw_choose(const GuiProfile *p, int count, int selected, int top, int confirm, int focused_replace) {
    if (!begin()) return;
    text(&font_title, 64, 158, "Choose a save to overwrite", C_TEXT);
    text(&font_body, 64, 198, "Close the game first, and keep a backup of the save.", C_MUTED);
    char pos[32]; snprintf(pos, sizeof(pos), "%d / %d", selected + 1, count);
    text(&font_body, W - 64 - text_width(&font_body, pos, (size_t)-1), 158, pos, C_MUTED);

    static const u32 avatar[] = {RGB(94, 204, 188), RGB(236, 190, 92), RGB(140, 160, 240), RGB(232, 120, 160), RGB(130, 210, 120)};
    for (int row = 0; row < 4 && top + row < count; row++) {
        int i = top + row, y = 230 + row * 96;
        const GuiProfile *pr = &p[i];
        if (i == selected) round_rect(60, y - 4, 1160, 92, 20, C_ACCENT);
        round_rect(64, y, 1152, 84, 17, i == selected ? C_PANEL2 : C_PANEL);
        unsigned hash = 0;
        for (const char *s = pr->name; *s; s++) hash = hash * 31 + (unsigned char)*s;
        circle(116, y + 42, 26, avatar[hash % 5]);
        char initial[2] = {pr->name[0] && (unsigned char)pr->name[0] < 0x80 ? pr->name[0] : '?', 0};
        if (initial[0] >= 'a' && initial[0] <= 'z') initial[0] -= 32;
        text_center(&font_bold, 116, y + 52, initial, C_BG);
        text(&font_bold, 164, y + 40, pr->name, C_TEXT);
        text(&font_small, 164, y + 68, pr->full ? "Seedsow Lullaby (full game)" : "Seedsow Lullaby Demo", C_MUTED);
        const char *badge = pr->full ? "FULL GAME" : "DEMO";
        int bw = text_width(&font_small, badge, (size_t)-1) + 32;
        round_rect(1216 - 28 - bw, y + 25, bw, 34, 17, pr->full ? C_GOLD : C_ACCENT);
        text(&font_small, 1216 - 28 - bw + 16, y + 50, badge, C_BG);
    }
    if (top > 0) text_center(&font_small, W / 2, 222, "more above", C_MUTED);
    if (top + 4 < count) text_center(&font_small, W / 2, 634, "more below", C_MUTED);

    if (!confirm) {
        hint(48, "A", "Select");
        hint(200, "B", "Back");
    }

    if (confirm) {
        const GuiProfile *pr = &p[selected];
        shade(170);
        round_rect(286, 160, 708, 420, 24, C_ACCENT);
        round_rect(289, 163, 702, 414, 22, C_PANEL);
        circle(354, 232, 28, C_GOLD);
        fill(351, 214, 6, 24, C_PANEL);
        circle(354, 247, 4, C_PANEL);
        text_center(&font_title, 640, 286, "Overwrite this save?", C_TEXT);
        char who[128];
        snprintf(who, sizeof(who), "%s  -  %s", pr->name, pr->full ? "Full game" : "Demo");
        int message_y = wrap(&font_bold, 330, 330, 620, 34, who, C_ACCENT, 1) + 12;
        wrap(&font_small, 330, message_y, 620, 28,
             "Files in this profile's save will be replaced and committed. This cannot be undone without a backup.",
             C_MUTED, 0);
        round_rect(330, 494, 300, 56, 28, focused_replace ? C_ACCENT : C_PANEL2);
        int replace_x = 480 - (44 + text_width(&font_bold, "Replace", (size_t)-1)) / 2;
        circle(replace_x + 17, 522, 17, focused_replace ? C_PANEL : C_TEXT);
        text_center(&font_bold, replace_x + 17, 532, "A", focused_replace ? C_ACCENT : C_PANEL);
        text(&font_bold, replace_x + 44, 532, "Replace", focused_replace ? C_PANEL : C_TEXT);
        round_rect(650, 494, 300, 56, 28, focused_replace ? C_PANEL2 : C_ACCENT);
        int cancel_x = 800 - (44 + text_width(&font_bold, "Back", (size_t)-1)) / 2;
        circle(cancel_x + 17, 522, 17, focused_replace ? C_TEXT : C_PANEL);
        text_center(&font_bold, cancel_x + 17, 532, "B", focused_replace ? C_PANEL : C_ACCENT);
        text(&font_bold, cancel_x + 44, 532, "Back", focused_replace ? C_TEXT : C_PANEL);
    }
    end();
}

int gui_choose(const GuiProfile *p, int count) {
    if (count <= 0) return -1;
    padUpdate(&pad);
    int selected = 0, top = 0, confirm = 0, focused_replace = 1;
    if (console) {
        puts("");
        for (int i = 0; i < count; i++) printf("%d. %s (%s)\n", i + 1, p[i].name, p[i].full ? "Full" : "Demo");
        puts("\nUp/Down selects, A installs, B returns to main menu.");
    }
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (confirm) {
            if (down & (HidNpadButton_Left  | HidNpadButton_Right |
                        HidNpadButton_StickLLeft | HidNpadButton_StickLRight)) focused_replace ^= 1;
            if (down & HidNpadButton_A) {
                if (focused_replace) return selected;
                confirm = 0;
            }
            if (down & HidNpadButton_B) { confirm = 0; }
        } else {
            if (down & HidNpadButton_B) return -1;
            if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) { selected = (selected + 1) % count; }
            if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) { selected = (selected + count - 1) % count; }
            if (down & HidNpadButton_A) {
                if (console) return selected;
                confirm = 1; focused_replace = 1;
            }
        }
        if (selected < top) top = selected;
        if (selected >= top + 4) top = selected - 3;
        if (ready) draw_choose(p, count, selected, top, confirm, focused_replace);
        else if (console) { printf("\rSelected: %-40.40s", p[selected].name); consoleUpdate(NULL); }
        if (!console) svcSleepThread(16000000);
    }
    return -1;
}

void gui_result(int ok, const char *heading, const char *detail) {
    if (console) {
        printf("\n%s\n%s\n\nA: Main Menu    B: Back\n", heading, detail ? detail : "");
        con_wait();
        return;
    }
    if (!ready) return;
    padUpdate(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_A) break;
        if (begin()) {
            /* redraw result every frame so compositor doesn't stall */
            round_rect(240, 140, 800, 470, 26, C_PANEL);
            circle(W / 2, 250, 58, ok ? C_ACCENT : C_RED);
            if (ok) check_mark(W / 2, 250, 28, 10, C_PANEL);
            else cross_mark(W / 2, 250, 22, 10, C_PANEL);
            wrap(&font_title, 280, 370, 720, 42, heading, C_TEXT, 1);
            wrap(&font_small, 300, 432, 680, 28, detail ? detail : "", C_MUTED, 1);
            hint(48, "A", "Main Menu");
            end();
        }
        svcSleepThread(16000000);
    }
}
