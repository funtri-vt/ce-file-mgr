#include "ui_progress.h"
#include <sys/timers.h>
#include <keypadc.h>
#include <graphx.h>

/* Timer 1 runs at 32,768 Hz; 1092 ticks ~= 33.3 ms (~30 FPS) */
#define PROGRESS_REFRESH_TICKS 1092U
#define TICKS_PER_MS           33U

static void render_progress_box(const ui_progress_t *prog, uint32_t tick) {
    const int box_x = 36;
    const int box_y = 84;
    const int box_w = 248;
    const int box_h = 72;
    const int bar_x = box_x + 12;
    const int bar_y = box_y + 36;
    const int bar_w = box_w - 24;
    const int bar_h = 14;

    /* Modal background & border */
    gfx_SetColor(255);
    gfx_FillRectangle(box_x, box_y, box_w, box_h);
    gfx_SetColor(0);
    gfx_Rectangle(box_x, box_y, box_w, box_h);
    gfx_FillRectangle(box_x, box_y, box_w, 15);

    /* Title bar */
    gfx_SetTextFGColor(255);
    gfx_SetTextXY(box_x + 6, box_y + 4);
    gfx_PrintString(prog->title ? prog->title : "Working...");

    /* Subtitle */
    gfx_SetTextFGColor(0);
    gfx_SetTextXY(bar_x, box_y + 21);
    if (prog->subtitle) {
        gfx_PrintString(prog->subtitle);
    }

    /* Progress bar outline */
    gfx_SetColor(0);
    gfx_Rectangle(bar_x, bar_y, bar_w, bar_h);

    if (prog->total > 0) {
        uint32_t clamped = (prog->current > prog->total) ? prog->total : prog->current;
        int fill_w = (int)(((uint64_t)clamped * (uint64_t)(bar_w - 2)) / prog->total);
        uint8_t pct = (uint8_t)(((uint64_t)clamped * 100ULL) / prog->total);

        gfx_SetColor(24);
        if (fill_w > 0) {
            gfx_FillRectangle(bar_x + 1, bar_y + 1, fill_w, bar_h - 2);
        }

        gfx_SetTextFGColor(0);
        gfx_SetTextXY(bar_x, bar_y + 18);
        gfx_PrintUInt(pct, 1);
        gfx_PrintString("%  (");
        gfx_PrintUInt((unsigned int)clamped, 1);
        gfx_PrintString("/");
        gfx_PrintUInt((unsigned int)prog->total, 1);
        gfx_PrintString(" B)");
    } else {
        /* Indeterminate sliding block driven by Timer 1 */
        int slider_w = 48;
        int travel = bar_w - 2 - slider_w;
        int offset = (int)((tick / 256U) % (uint32_t)(travel > 0 ? travel : 1));
        gfx_SetColor(24);
        gfx_FillRectangle(bar_x + 1 + offset, bar_y + 1, slider_w, bar_h - 2);
    }

    if (prog->allow_cancel) {
        gfx_SetTextFGColor(128);
        gfx_SetTextXY(box_x + box_w - 78, bar_y + 18);
        gfx_PrintString("[CLR] Cancel");
    }

    gfx_SwapDraw();
}

void ui_progress_begin(ui_progress_t *prog, const char *title, const char *subtitle, uint32_t total, bool allow_cancel) {
    prog->title = title;
    prog->subtitle = subtitle;
    prog->current = 0;
    prog->total = total;
    prog->allow_cancel = allow_cancel;
    prog->cancelled = false;

    /* Use Timer 1 exclusively (Timer 2 = usbdrvce, Timer 3 = TI-OS USB) */
    timer_Disable(1);
    timer_Set(1, 0);
    timer_Enable(1, TIMER_32K, TIMER_0INT, TIMER_UP);

    prog->last_draw_tick = 0;
    render_progress_box(prog, 0);
}

bool ui_progress_update(ui_progress_t *prog, uint32_t current, const char *subtitle) {
    prog->current = current;
    if (subtitle != NULL) {
        prog->subtitle = subtitle;
    }

    if (prog->allow_cancel) {
        kb_Scan();
        if (kb_Data[6] & kb_Clear) {
            prog->cancelled = true;
            return false;
        }
    }

    uint32_t now = timer_Get(1);
    if ((now - prog->last_draw_tick) >= PROGRESS_REFRESH_TICKS ||
        (prog->total > 0 && current >= prog->total)) {
        prog->last_draw_tick = now;
        render_progress_box(prog, now);
    }

    return true;
}

void ui_progress_pulse(const char *title, const char *subtitle, uint16_t duration_ms) {
    ui_progress_t prog;
    ui_progress_begin(&prog, title, subtitle, 0, false);

    uint32_t target_ticks = (uint32_t)duration_ms * TICKS_PER_MS;
    while (timer_Get(1) < target_ticks) {
        ui_progress_update(&prog, 0, NULL);
    }

    ui_progress_end(&prog);
}

void ui_progress_end(ui_progress_t *prog) {
    (void)prog;
    timer_Disable(1);
}