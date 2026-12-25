/**
 * apm: performance configurations (DESIGN.md §12). A program tells it which
 * clock speeds it wants in each performance mode. libnx opens it before the
 * applet service and gives up if that fails.
 *
 * The mode is always Normal (handheld), matching the applet service; the
 * docked toggle arrives with the stub upgrade map (§12). A configuration is
 * remembered per mode and read back, with no other effect: virtual time has
 * one speed.
 */
#ifndef SWITCH_HLE_SERVICES_APM_APM_H
#define SWITCH_HLE_SERVICES_APM_APM_H

#include <stdint.h>

#include "common/result.h"
#include "hle/hle.h"
#include "hle/services/sm/sm.h"

/* apm */
#define APM_CMD_OPEN_SESSION ((uint32_t)0)
#define APM_CMD_GET_PERFORMANCE_MODE ((uint32_t)1)
/* ISession */
#define APM_CMD_SET_PERFORMANCE_CONFIGURATION ((uint32_t)0)
#define APM_CMD_GET_PERFORMANCE_CONFIGURATION ((uint32_t)1)

typedef enum APM_Performance_Mode {
  APM_PERFORMANCE_MODE_NORMAL = 0,
  APM_PERFORMANCE_MODE_BOOST = 1,
  APM_PERFORMANCE_MODE_COUNT,
} APM_Performance_Mode;

/* CPU 1020 MHz, GPU 307.2 MHz, memory 1331.2 MHz: Horizon's default, used
 * here for both modes until a program sets its own. */
#define APM_CONFIGURATION_DEFAULT ((uint32_t)0x00020003)

typedef struct APM_Context {
  uint32_t configuration[APM_PERFORMANCE_MODE_COUNT];
} APM_Context;

void apm_init(APM_Context *apm);
void apm_reset(APM_Context *apm);
/* Registers apm. sm_register_service's errors. */
Error apm_register(APM_Context *apm, SM_Context *sm);

extern const Service_Interface apm_interface;
/* A mode other than the two is HLE_RESULT_INVALID_ENUM_VALUE here: what
 * Horizon answers is not documented. */
extern const Service_Interface apm_session_interface;

#endif /* SWITCH_HLE_SERVICES_APM_APM_H */
