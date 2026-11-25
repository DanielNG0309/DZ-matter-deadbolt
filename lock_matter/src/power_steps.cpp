/*
 * Idle-current bench test (CONFIG_LOCK_POWER_STEPS, power_test.conf): switches the idle
 * suspects off one at a time, at fixed times after boot, so one PPK2 capture shows each one's
 * share as a step down. Not for normal builds: SMP advertising and the console stay off until
 * the next reset. (The NOR step is gone: src/nor_dpd.c does it at boot.)
 */

#include "power_steps.h"

#include <dfu_smp_service/dfu_smp_service.h>
#include <platform/CHIPDeviceLayer.h>

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>

LOG_MODULE_REGISTER(power_steps, LOG_LEVEL_INF);

namespace {

constexpr uint32_t kFirstStepS = 150; /* after the Thread/Matter attach settles */
constexpr uint32_t kStepS = 90;

int sStep;
void StepHandler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(sStepWork, StepHandler);

void StepHandler(struct k_work *)
{
	switch (++sStep) {
	case 1:
		LOG_INF("power step 1 (t=%u s): SMP advertising off", k_uptime_seconds());
		chip::DeviceLayer::SystemLayer().ScheduleLambda([] {
			if (DoorLock::DfuSmpService::IsSmpEnabled()) {
				DoorLock::DfuSmpService::Toggle();
			}
		});
		break;
	case 2:
		LOG_INF("power step 2 (t=%u s): console UART suspended, no more logs",
			k_uptime_seconds());
		k_msleep(100);
		pm_device_action_run(DEVICE_DT_GET(DT_CHOSEN(zephyr_console)), PM_DEVICE_ACTION_SUSPEND);
		return;
	default:
		return;
	}
	k_work_schedule(&sStepWork, K_SECONDS(kStepS));
}

} // namespace

namespace PowerSteps {

void Start()
{
	LOG_INF("power steps: first at %u s, then every %u s", kFirstStepS, kStepS);
	k_work_schedule(&sStepWork, K_SECONDS(kFirstStepS));
}

} // namespace PowerSteps
