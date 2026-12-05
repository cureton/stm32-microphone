#ifdef EVENT_TRACE

#include "trace.h"
#include "ptt.h"

volatile struct trace_event trace_buf[TRACE_LEN];
volatile uint32_t trace_count;

/* Called from the main loop only (USB is polled), so no locking needed. */
void trace(uint8_t type, uint8_t a, uint8_t b)
{
    volatile struct trace_event *e = &trace_buf[trace_count % TRACE_LEN];

    e->ms = ptt_millis();
    e->type = type;
    e->a = a;
    e->b = b;
    trace_count++;
}

#endif /* EVENT_TRACE */
