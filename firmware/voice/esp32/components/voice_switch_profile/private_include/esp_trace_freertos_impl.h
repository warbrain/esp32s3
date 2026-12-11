#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void voice_switch_profile_task_out(const void *task, int core);
void voice_switch_profile_task_in(const void *task, int core);
void voice_switch_profile_task_created(const void *task, const char *name);
void voice_switch_profile_task_deleted(const void *task);
void voice_switch_profile_irq_enter(int core);
void voice_switch_profile_irq_exit(int core);

#ifdef __cplusplus
}
#endif

/* The kernel holds its lock across task creation, deletion and scheduling.
 * Read names only during creation. The switch path uses registered handles. */
#define traceTASK_CREATE(task) voice_switch_profile_task_created((task), (task)->pcTaskName)
#define traceTASK_DELETE(task) voice_switch_profile_task_deleted(task)
#define traceTASK_SWITCHED_OUT() voice_switch_profile_task_out(pxCurrentTCBs[portGET_CORE_ID()], portGET_CORE_ID())
#define traceTASK_SWITCHED_IN() voice_switch_profile_task_in(pxCurrentTCBs[portGET_CORE_ID()], portGET_CORE_ID())
#define traceISR_ENTER(source) ((void)(source), voice_switch_profile_irq_enter(portGET_CORE_ID()))
#define traceISR_EXIT() voice_switch_profile_irq_exit(portGET_CORE_ID())
#define traceISR_EXIT_TO_SCHEDULER() voice_switch_profile_irq_exit(portGET_CORE_ID())
