/**
 * appletOE: the applet service, as an application sees it (DESIGN.md §12,
 * item 8). It tells a program whether it is in focus, docked or asked to
 * quit, creates its layers, and is how a program ends.
 *
 * Interfaces, all over one state. appletOE's one command returns a proxy,
 * whose commands return the rest:
 *   ICommonStateGetter    messages, focus, operation mode
 *   ISelfController       exit, managed layers, notification switches
 *   IWindowController     the applet resource user id
 *   IApplicationFunctions NotifyRunning
 *   IAudioController, IDisplayController, ILibraryAppletCreator,
 *   IDebugFunctions       open, but every command is NotImplemented
 * appletAE is not registered: it is for library and system applets, and
 * Voland's programs run as applications.
 *
 * The state is that of one application running handheld and undisturbed:
 *   - InFocus from the start, with one FocusStateChanged message pending.
 *     libnx sees the focus and does not wait; a program that waits for the
 *     message first gets it.
 *   - Handheld, performance mode Normal, 1280x720. The docked toggle comes
 *     with the stub upgrade map (§12).
 *   - The message event is signaled exactly while a message is queued.
 *     The queue holds each kind once; a second one of a kind is dropped, as
 *     both would say "look again".
 *
 * Exit. ISelfController Exit ends every thread (scheduler_exit_all), as
 * ExitProcess does. A program built as an application ends this way: libnx
 * sends Exit and sleeps until it is killed. LockExit only delays an exit the
 * host asks for: applet_request_exit queues ExitRequest either way, and the
 * program decides when to go.
 *
 * Settings that change nothing here are accepted: the notification switches,
 * screenshots, idle detection, auto sleep, CPU boost. Library applets
 * (software keyboard, controller, error) are NotImplemented and logged until
 * their own work.
 *
 * NotImplemented for every unknown command, logged (§12).
 */
#ifndef SWITCH_HLE_SERVICES_APPLET_APPLET_H
#define SWITCH_HLE_SERVICES_APPLET_APPLET_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "hle/hle.h"
#include "hle/services/sm/sm.h"
#include "hle/services/vi/vi.h"

/* appletOE: {u64 reserved}, pid, process handle -> IApplicationProxy */
#define APPLET_CMD_OPEN_APPLICATION_PROXY ((uint32_t)0)

/* IApplicationProxy */
#define APPLET_CMD_GET_COMMON_STATE_GETTER ((uint32_t)0)
#define APPLET_CMD_GET_SELF_CONTROLLER ((uint32_t)1)
#define APPLET_CMD_GET_WINDOW_CONTROLLER ((uint32_t)2)
#define APPLET_CMD_GET_AUDIO_CONTROLLER ((uint32_t)3)
#define APPLET_CMD_GET_DISPLAY_CONTROLLER ((uint32_t)4)
#define APPLET_CMD_GET_LIBRARY_APPLET_CREATOR ((uint32_t)11)
#define APPLET_CMD_GET_APPLICATION_FUNCTIONS ((uint32_t)20)
#define APPLET_CMD_GET_DEBUG_FUNCTIONS ((uint32_t)1000)

/* ICommonStateGetter */
#define APPLET_CMD_GET_EVENT_HANDLE ((uint32_t)0)
#define APPLET_CMD_RECEIVE_MESSAGE ((uint32_t)1)
#define APPLET_CMD_GET_OPERATION_MODE ((uint32_t)5)
#define APPLET_CMD_GET_PERFORMANCE_MODE ((uint32_t)6)
#define APPLET_CMD_GET_BOOT_MODE ((uint32_t)8)
#define APPLET_CMD_GET_CURRENT_FOCUS_STATE ((uint32_t)9)
#define APPLET_CMD_GET_DEFAULT_DISPLAY_RESOLUTION ((uint32_t)60)
#define APPLET_CMD_GET_DEFAULT_DISPLAY_RESOLUTION_CHANGE_EVENT ((uint32_t)61) /* never signaled */
#define APPLET_CMD_SET_CPU_BOOST_MODE ((uint32_t)66)                          /* no effect */

/* ISelfController. Those marked * are accepted without effect. */
#define APPLET_CMD_EXIT ((uint32_t)0)
#define APPLET_CMD_LOCK_EXIT ((uint32_t)1)                                  /* * */
#define APPLET_CMD_UNLOCK_EXIT ((uint32_t)2)                                /* * */
#define APPLET_CMD_SET_SCREEN_SHOT_PERMISSION ((uint32_t)10)                /* * */
#define APPLET_CMD_SET_OPERATION_MODE_CHANGED_NOTIFICATION ((uint32_t)11)   /* * */
#define APPLET_CMD_SET_PERFORMANCE_MODE_CHANGED_NOTIFICATION ((uint32_t)12) /* * */
#define APPLET_CMD_SET_FOCUS_HANDLING_MODE ((uint32_t)13)                   /* * */
#define APPLET_CMD_SET_RESTART_MESSAGE_ENABLED ((uint32_t)14)               /* * */
#define APPLET_CMD_SET_OUT_OF_FOCUS_SUSPENDING_ENABLED ((uint32_t)16)       /* * */
#define APPLET_CMD_CREATE_MANAGED_DISPLAY_LAYER ((uint32_t)40)
#define APPLET_CMD_SET_IDLE_TIME_DETECTION_EXTENSION ((uint32_t)62)
#define APPLET_CMD_GET_IDLE_TIME_DETECTION_EXTENSION ((uint32_t)63)
#define APPLET_CMD_REPORT_USER_IS_ACTIVE ((uint32_t)65)                     /* * */
#define APPLET_CMD_SET_AUTO_SLEEP_DISABLED ((uint32_t)68)
#define APPLET_CMD_IS_AUTO_SLEEP_DISABLED ((uint32_t)69)
#define APPLET_CMD_GET_ACCUMULATED_SUSPENDED_TICK_VALUE ((uint32_t)90)         /* 0 */
#define APPLET_CMD_GET_ACCUMULATED_SUSPENDED_TICK_CHANGED_EVENT ((uint32_t)91) /* never signaled */

/* IWindowController */
#define APPLET_CMD_GET_APPLET_RESOURCE_USER_ID ((uint32_t)1)
#define APPLET_CMD_ACQUIRE_FOREGROUND_RIGHTS ((uint32_t)10) /* no effect */

/* IApplicationFunctions */
#define APPLET_CMD_NOTIFY_RUNNING ((uint32_t)40)

/* Module 128. */
#define APPLET_RESULT_NO_MESSAGES HLE_MAKE_RESULT(128, 3) /* 0x680 */
/* CreateManagedDisplayLayer with VI_MAX_LAYERS in use. Horizon's value is
 * not known; it has more layers than a program asks for. */
#define APPLET_RESULT_OUT_OF_LAYERS VI_RESULT_OPERATION_FAILED

/* The kernel uses the process id for this too. Nonzero: libnx treats 0 as
 * "none" and then draws to a stray layer. */
#define APPLET_RESOURCE_USER_ID PROCESS_GUEST_PROCESS_ID

typedef enum Applet_Message {
  APPLET_MESSAGE_EXIT_REQUEST = 4,
  APPLET_MESSAGE_FOCUS_STATE_CHANGED = 15,
  APPLET_MESSAGE_RESUME = 16,
  APPLET_MESSAGE_OPERATION_MODE_CHANGED = 30,
  APPLET_MESSAGE_PERFORMANCE_MODE_CHANGED = 31,
} Applet_Message;
#define APPLET_MESSAGE_KINDS 5u

typedef enum Applet_Focus_State {
  APPLET_FOCUS_IN_FOCUS = 1,
  APPLET_FOCUS_OUT_OF_FOCUS = 2,
  APPLET_FOCUS_BACKGROUND = 3,
} Applet_Focus_State;

typedef enum Applet_Operation_Mode {
  APPLET_OPERATION_MODE_HANDHELD = 0,
  APPLET_OPERATION_MODE_CONSOLE = 1,
} Applet_Operation_Mode;

typedef struct Applet_Context {
  HLE_Context *hle;
  VI_Context *vi; /* managed layers */
  Applet_Message messages[APPLET_MESSAGE_KINDS]; /* oldest first */
  uint32_t message_count;
  /* Event_Pool slots, EVENT_NO_SLOT until first asked for. */
  uint32_t message_event;
  uint32_t resolution_event;
  uint32_t suspended_tick_event;
  uint32_t idle_time_extension; /* kept to be read back */
  bool auto_sleep_disabled;     /* likewise */
} Applet_Context;

/* Both pointers must outlive the context. */
void applet_init(Applet_Context *applet, HLE_Context *hle, VI_Context *vi);
/* Back to its state after applet_init. On program unload, before
 * hle_reset_process_state. Its layers go with vi_reset. */
void applet_reset(Applet_Context *applet);
/* Registers appletOE. sm_register_service's errors. */
Error applet_register(Applet_Context *applet, SM_Context *sm);

/* The host asks the program to quit: queues ExitRequest. For the CLI and the
 * web page's stop button; a program may take its time or ignore it. */
void applet_request_exit(Applet_Context *applet);

extern const Service_Interface applet_oe_interface;
extern const Service_Interface applet_application_proxy_interface;
extern const Service_Interface applet_common_state_getter_interface;
extern const Service_Interface applet_self_controller_interface;
extern const Service_Interface applet_window_controller_interface;
extern const Service_Interface applet_application_functions_interface;
extern const Service_Interface applet_audio_controller_interface;
extern const Service_Interface applet_display_controller_interface;
extern const Service_Interface applet_library_applet_creator_interface;
extern const Service_Interface applet_debug_functions_interface;

#endif /* SWITCH_HLE_SERVICES_APPLET_APPLET_H */
