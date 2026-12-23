/**
 * Something a guest thread can wait on (scheduler.h: scheduler_wait_current,
 * wait_object_signal, wait_object_clear): a thread's exit, an event
 * (event.h). Its own header (v3.50) so that event.h, which hle.h
 * includes, needs neither thread.h nor scheduler.h.
 */
#ifndef SWITCH_HLE_KERNEL_WAIT_OBJECT_H
#define SWITCH_HLE_KERNEL_WAIT_OBJECT_H

#include <stdbool.h>

typedef struct Wait_Object {
  bool signaled;
} Wait_Object;

#endif /* SWITCH_HLE_KERNEL_WAIT_OBJECT_H */
