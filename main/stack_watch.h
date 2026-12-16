/* How much of its stack each task has used at its fullest. Built only with
 * CONFIG_ZBC_STACK_WATCH; without it the calls below are empty inlines.
 *
 * Every stack is a piece of the heap that is held for as long as its task runs,
 * so one sized by guess is either memory nobody can use or an overflow waiting
 * for its day. This gives `stacks` in /api/status's `heap`: per task the size and
 * the bytes never touched since it started (FreeRTOS fills a new stack with a
 * pattern and looks how far that is intact). Only as good as what the task was
 * put through - a pairing, a restore, a device's firmware - before it was read.
 *
 * A task that ends takes its stack along, and those that only run for a pairing or
 * a transfer are never there to be seen, so vTaskDelete is wrapped
 * (main/CMakeLists.txt) and the fullest of each name is kept in a table of
 * ended ones. */
#pragma once

#include <stdint.h>

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* `ended` is how many tasks of this name have ended; 0 for one that is running. */
typedef void (*stack_watch_row_t)(void *ctx, const char *name, uint32_t size, uint32_t unused,
                                  uint32_t ended);

#if CONFIG_ZBC_STACK_WATCH
/* Calls `row` for every running task, then for every name that has ended. One
 * caller at a time: the HTTP task. */
void stack_watch_each(stack_watch_row_t row, void *ctx);
#else
static inline void stack_watch_each(stack_watch_row_t row, void *ctx)
{
    (void)row;
    (void)ctx;
}
#endif

#ifdef __cplusplus
}
#endif
