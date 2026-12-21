/* Redmi K30 Pro (lmi) PM8150B FG-Gen4 + SMB5 battery sample & SPMI lock. APSL 2.0. */
#ifndef _LMI_BATTERY_H_
#define _LMI_BATTERY_H_

#include <sys/types.h>

struct lmi_battery_sample {
	uint32_t percent;
	int32_t  percent_hundredths;
	uint32_t voltage_mv;
	int32_t  current_ma;            /* positive while charging (Apple convention) */
	int32_t  temperature_hundredths;/* Celsius * 100 */
	int32_t  status;                /* 1=charging, 2=discharging, 3=not_charging, 4=full */
	bool     present;
	bool     external;
	bool     charging;
	bool     full;
};

#ifdef __cplusplus
extern "C" {
#endif
void lmi_battery_publish(const struct lmi_battery_sample *sample);
void lmi_spmi_lock(void);
void lmi_spmi_unlock(void);
int  lmi_battery_temperature(void);
void lmi_torch_init(void);
void lmi_torch_publish_dt(void);
#ifdef __cplusplus
}
#endif

#endif
