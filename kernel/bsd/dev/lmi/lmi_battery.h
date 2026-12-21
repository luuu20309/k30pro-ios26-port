/* Redmi K30 Pro read-only battery sample. APSL 2.0. */
#ifndef _LMI_BATTERY_H_
#define _LMI_BATTERY_H_

#include <sys/types.h>

struct lmi_battery_sample {
	uint32_t percent;
	uint32_t voltage_mv;
	int32_t current_ma;
	bool present;
	bool external;
	bool charging;
};

#ifdef __cplusplus
extern "C" {
#endif
void lmi_battery_publish(const struct lmi_battery_sample *sample);
#ifdef __cplusplus
}
#endif

#endif
