#ifndef UI_PROGRESS_H
#define UI_PROGRESS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *title;
    const char *subtitle;
    uint32_t    current;
    uint32_t    total;
    uint32_t    last_draw_tick;
    bool        allow_cancel;
    bool        cancelled;
} ui_progress_t;

/**
 * Starts Timer 1 (32,768 Hz) and draws the initial progress modal.
 * Set total = 0 for an indeterminate/timed activity bar.
 */
void ui_progress_begin(ui_progress_t *prog, const char *title, const char *subtitle, uint32_t total, bool allow_cancel);

/**
 * Updates progress and redraws at most ~30 times per second using Timer 1.
 * Returns false if the user pressed [CLEAR] when allow_cancel is true.
 */
bool ui_progress_update(ui_progress_t *prog, uint32_t current, const char *subtitle);

/**
 * Runs a brief timed animation for blocking OS operations (e.g., Flash Archive)
 * so the user gets visual confirmation before/after TI-OS writes Flash.
 */
void ui_progress_pulse(const char *title, const char *subtitle, uint16_t duration_ms);

/**
 * Stops Timer 1 cleanly.
 */
void ui_progress_end(ui_progress_t *prog);

#ifdef __cplusplus
}
#endif

#endif /* UI_PROGRESS_H */