#include <zephyr/kernel.h>
#include <zephyr/drivers/pwm.h>

#include "servo.h"

static const struct pwm_dt_spec servo = PWM_DT_SPEC_GET(DT_PATH(zephyr_user));

static void stop_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	servo_stop();
}

static K_WORK_DELAYABLE_DEFINE(stop_work, stop_work_handler);

static int set_pulse(uint32_t us)
{
	int err = pwm_set_pulse_dt(&servo, PWM_USEC(us));

	if (err) {
		printk("pwm_set_pulse_dt(%u us) failed: %d\n", us, err);
	}
	return err;
}

int servo_init(void)
{
	if (!pwm_is_ready_dt(&servo)) {
		printk("PWM device not ready\n");
		return -ENODEV;
	}
	printk("servo on %s ch %u, period %u ns\n", servo.dev->name, servo.channel,
	       servo.period);
	return set_pulse(0);
}

int servo_run(uint32_t pulse_us, uint32_t ms)
{
	int err;

	if (pulse_us < SERVO_PULSE_MIN_US || pulse_us > SERVO_PULSE_MAX_US) {
		return -EINVAL;
	}
	ms = MIN(MAX(ms, 1), SERVO_RUN_MAX_MS);

	err = set_pulse(pulse_us);
	if (err) {
		return err;
	}
	k_work_reschedule(&stop_work, K_MSEC(ms));
	printk("servo %u us for %u ms\n", pulse_us, ms);
	return 0;
}

int servo_stop(void)
{
	k_work_cancel_delayable(&stop_work);
	printk("servo off\n");
	return set_pulse(0);
}
