/* See stack_watch.h. */
#include "stack_watch.h"

#if CONFIG_ZBC_STACK_WATCH

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/freertos_debug.h"

#define LIVE_ROWS  36
#define ENDED_ROWS 16

typedef struct {
    char     name[configMAX_TASK_NAME_LEN];
    uint32_t size;
    uint32_t unused;
    uint32_t ended;
} stack_row_t;

static stack_row_t  s_live[LIVE_ROWS];      /* the HTTP task's alone */
static stack_row_t  s_ended[ENDED_ROWS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* The scheduler is suspended, or `h` is the task running. */
static stack_row_t read_stack(TaskHandle_t h)
{
    stack_row_t    row = { 0 };
    TaskSnapshot_t snap;
    strlcpy(row.name, pcTaskGetName(h), sizeof(row.name));
    if (vTaskGetSnapshot(h, &snap) == pdTRUE) {
        row.size = (uint32_t)((uintptr_t)snap.pxEndOfStack - (uintptr_t)xTaskGetStackStart(h));
    }
    row.unused = (uint32_t)uxTaskGetStackHighWaterMark(h);
    return row;
}

void __real_vTaskDelete(TaskHandle_t h);
void __wrap_vTaskDelete(TaskHandle_t h)
{
    stack_row_t row = read_stack(h ? h : xTaskGetCurrentTaskHandle());
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < ENDED_ROWS; i++) {
        stack_row_t *e = &s_ended[i];
        if (e->ended && strcmp(e->name, row.name) != 0) {
            continue;
        }
        if (!e->ended || row.unused < e->unused) {
            row.ended = e->ended;
            *e        = row;
        }
        e->ended++;
        break;
    }
    portEXIT_CRITICAL(&s_mux);
    __real_vTaskDelete(h);
}

void stack_watch_each(stack_watch_row_t row, void *ctx)
{
    /* No task may end between being found and being read. */
    size_t         n  = 0;
    TaskIterator_t it = { 0 };
    vTaskSuspendAll();
    while (n < LIVE_ROWS && xTaskGetNext(&it) != -1) {
        if (it.pxTaskHandle) {       /* NULL: an entry the kernel finds broken */
            s_live[n++] = read_stack(it.pxTaskHandle);
        }
    }
    xTaskResumeAll();
    for (size_t i = 0; i < n; i++) {
        row(ctx, s_live[i].name, s_live[i].size, s_live[i].unused, 0);
    }
    for (int i = 0; i < ENDED_ROWS; i++) {
        portENTER_CRITICAL(&s_mux);
        const stack_row_t e = s_ended[i];
        portEXIT_CRITICAL(&s_mux);
        if (e.ended) {
            row(ctx, e.name, e.size, e.unused, e.ended);
        }
    }
}

#endif /* CONFIG_ZBC_STACK_WATCH */
