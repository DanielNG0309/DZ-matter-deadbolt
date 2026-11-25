#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#include "lock.h"
#include "servo.h"

#define PULSE_CW_US      2000
#define PULSE_CCW_US     1000
#define MOVE_MAX_MS      (SERVO_RUN_MAX_MS - 1000)
/* The servo module stops on its own this long after our timeout, as a backstop. */
#define SERVO_BACKSTOP_MS 200
#define REED_DEBOUNCE_MS  5

enum move {
	MOVE_NONE,
	MOVE_CLOSE,
	MOVE_OPEN,
	MOVE_RAW,
};

static const char *const move_name[] = {"none", "lock", "unlock", "raw"};

static const struct gpio_dt_spec reed_locked =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), reed_locked_gpios);
static const struct gpio_dt_spec reed_unlocked =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), reed_unlocked_gpios);
static const struct gpio_dt_spec relay = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), relay_gpios);

static struct gpio_callback reed_cb_data;
static lock_reed_cb reed_cb;
static lock_result_cb result_cb;

static K_MUTEX_DEFINE(lock_mutex);
static enum move move;
static int64_t move_start;
static int last_locked = -1;
static int last_unlocked = -1;

static void reeds_text(char *buf, size_t len, int locked, int unlocked)
{
	const char *state;

	if (locked < 0 || unlocked < 0) {
		state = "error";
	} else if (locked && unlocked) {
		state = "fault";
	} else if (locked) {
		state = "locked";
	} else if (unlocked) {
		state = "unlocked";
	} else {
		state = "between";
	}
	snprintf(buf, len, "%s L=%d U=%d", state, locked, unlocked);
}

void lock_reeds_str(char *buf, size_t len)
{
	reeds_text(buf, len, gpio_pin_get_dt(&reed_locked), gpio_pin_get_dt(&reed_unlocked));
}

enum lock_position lock_position(void)
{
	int locked = gpio_pin_get_dt(&reed_locked);
	int unlocked = gpio_pin_get_dt(&reed_unlocked);

	if (locked < 0 || unlocked < 0 || (locked && unlocked)) {
		return LOCK_POS_FAULT;
	}
	if (locked) {
		return LOCK_POS_LOCKED;
	}
	return unlocked ? LOCK_POS_UNLOCKED : LOCK_POS_BETWEEN;
}

bool lock_moving(void)
{
	bool moving;

	k_mutex_lock(&lock_mutex, K_FOREVER);
	moving = move != MOVE_NONE;
	k_mutex_unlock(&lock_mutex);
	return moving;
}

/* Stop the motor and drop the relay. Call with lock_mutex held. */
static void halt(void)
{
	servo_stop();
	gpio_pin_set_dt(&relay, 0);
}

/* End the current move with a result line. Call with lock_mutex held; fills result. */
static void finish(const char *outcome, char *result, size_t len)
{
	uint32_t ms = (uint32_t)(k_uptime_get() - move_start);
	char reeds[24];

	halt();
	lock_reeds_str(reeds, sizeof(reeds));
	snprintf(result, len, "%s %s %u ms (%s)", move_name[move], outcome, ms, reeds);
	printk("%s\n", result);
	move = MOVE_NONE;
}

static void report(const char *result)
{
	if (result[0] != '\0' && result_cb != NULL) {
		result_cb(result);
	}
}

static void timeout_handler(struct k_work *work)
{
	char result[64] = "";

	ARG_UNUSED(work);
	k_mutex_lock(&lock_mutex, K_FOREVER);
	if (move != MOVE_NONE) {
		finish(move == MOVE_RAW ? "done" : "timeout", result, sizeof(result));
	}
	k_mutex_unlock(&lock_mutex);
	report(result);
}

static K_WORK_DELAYABLE_DEFINE(timeout_work, timeout_handler);

static void reed_handler(struct k_work *work)
{
	int locked = gpio_pin_get_dt(&reed_locked);
	int unlocked = gpio_pin_get_dt(&reed_unlocked);
	char result[64] = "";
	char reeds[24];
	bool changed;

	ARG_UNUSED(work);
	k_mutex_lock(&lock_mutex, K_FOREVER);
	changed = locked != last_locked || unlocked != last_unlocked;
	last_locked = locked;
	last_unlocked = unlocked;

	if (locked > 0 && unlocked > 0 && move != MOVE_NONE) {
		finish("fault: both reeds closed", result, sizeof(result));
	} else if ((move == MOVE_CLOSE && locked > 0) || (move == MOVE_OPEN && unlocked > 0)) {
		finish("ok", result, sizeof(result));
	}
	if (result[0] != '\0') {
		k_work_cancel_delayable(&timeout_work);
	}
	k_mutex_unlock(&lock_mutex);

	if (changed) {
		reeds_text(reeds, sizeof(reeds), locked, unlocked);
		printk("reeds: %s\n", reeds);
		if (reed_cb != NULL) {
			reed_cb(reeds);
		}
	}
	report(result);
}

static K_WORK_DELAYABLE_DEFINE(reed_work, reed_handler);

static void reed_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_work_reschedule(&reed_work, K_MSEC(REED_DEBOUNCE_MS));
}

static int start(enum move m, uint32_t pulse_us, uint32_t ms)
{
	int err;

	if (ms == 0 || ms > MOVE_MAX_MS) {
		return -EINVAL;
	}

	k_mutex_lock(&lock_mutex, K_FOREVER);
	if ((m == MOVE_CLOSE && gpio_pin_get_dt(&reed_locked) > 0) ||
	    (m == MOVE_OPEN && gpio_pin_get_dt(&reed_unlocked) > 0)) {
		k_mutex_unlock(&lock_mutex);
		return -EALREADY;
	}

	/* Relay and PWM start together, and halt() drops both together. Later revision: wait
	 * ~50 ms after the relay before PWM, and drop the relay ~200 ms after PWM stops, if the
	 * 3V3 rail dips or the servo twitches.
	 */
	gpio_pin_set_dt(&relay, 1);
	err = servo_run(pulse_us, ms + SERVO_BACKSTOP_MS);
	if (err) {
		halt();
		move = MOVE_NONE;
	} else {
		move = m;
		move_start = k_uptime_get();
		k_work_reschedule(&timeout_work, K_MSEC(ms));
		printk("%s: %u us, relay on, timeout %u ms\n", move_name[m], pulse_us, ms);
	}
	k_mutex_unlock(&lock_mutex);
	return err;
}

int lock_close(uint32_t timeout_ms)
{
	return start(MOVE_CLOSE, PULSE_CCW_US, timeout_ms);
}

int lock_open(uint32_t timeout_ms)
{
	return start(MOVE_OPEN, PULSE_CW_US, timeout_ms);
}

int lock_raw(uint32_t pulse_us, uint32_t ms)
{
	return start(MOVE_RAW, pulse_us, ms);
}

int lock_stop(void)
{
	k_mutex_lock(&lock_mutex, K_FOREVER);
	k_work_cancel_delayable(&timeout_work);
	halt();
	move = MOVE_NONE;
	k_mutex_unlock(&lock_mutex);
	return 0;
}

int lock_relay(bool on)
{
	int err;

	k_mutex_lock(&lock_mutex, K_FOREVER);
	if (!on && move != MOVE_NONE) {
		/* Never cut power under a running move without stopping it. */
		k_work_cancel_delayable(&timeout_work);
		servo_stop();
		move = MOVE_NONE;
	}
	err = gpio_pin_set_dt(&relay, on);
	k_mutex_unlock(&lock_mutex);
	printk("relay %s\n", on ? "on" : "off");
	return err;
}

static int config_reed(const struct gpio_dt_spec *reed)
{
	int err;

	if (!gpio_is_ready_dt(reed)) {
		return -ENODEV;
	}
	err = gpio_pin_configure_dt(reed, GPIO_INPUT);
	if (!err) {
		err = gpio_pin_interrupt_configure_dt(reed, GPIO_INT_EDGE_BOTH);
	}
	return err;
}

int lock_init(lock_reed_cb reed_callback, lock_result_cb result_callback)
{
	int err;

	reed_cb = reed_callback;
	result_cb = result_callback;

	if (!gpio_is_ready_dt(&relay)) {
		return -ENODEV;
	}
	err = gpio_pin_configure_dt(&relay, GPIO_OUTPUT_INACTIVE);
	if (err) {
		printk("relay config failed: %d\n", err);
		return err;
	}

	err = config_reed(&reed_locked);
	if (!err) {
		err = config_reed(&reed_unlocked);
	}
	if (err) {
		printk("reed config failed: %d\n", err);
		return err;
	}

	/* Both reeds sit on gpio1. */
	gpio_init_callback(&reed_cb_data, reed_isr,
			   BIT(reed_locked.pin) | BIT(reed_unlocked.pin));
	err = gpio_add_callback(reed_locked.port, &reed_cb_data);
	if (err) {
		return err;
	}

	/* Report the initial state. */
	k_work_reschedule(&reed_work, K_NO_WAIT);
	return 0;
}
