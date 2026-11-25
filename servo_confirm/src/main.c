/*
 * Deadbolt bench firmware: MG90S continuous-rotation servo on XIAO D3, powered through the
 * relay module on D10, with reeds on D1 (bolt locked / closed position) and D2 (bolt
 * unlocked / open position). The servo never moves at boot.
 *
 * BLE: connect to "DoorServo" and write UTF-8 text to the "Servo command" characteristic:
 *   lock [ms]        counter-clockwise until the LOCKED reed (D1) closes, default 3000 ms
 *   unlock [ms]      clockwise until the UNLOCKED reed (D2) closes, default 3000 ms
 *   cw [ms]          full speed clockwise (2000 us), ignores the reeds
 *   ccw [ms]         full speed counter-clockwise (1000 us), ignores the reeds
 *   <us> [ms]        any pulse width 500..2500 us, ignores the reeds
 *   stop | off       stop now, relay off
 *   relay on|off     switch servo power by hand
 *   reeds            reply with the reed state
 * Every move powers the relay, stops by itself after ms (max 9000) and drops the relay.
 * Auto-relock: any unlock (BLE or the shell), even when already unlocked, (re)starts a
 * RELOCK_DELAY_S timer that then runs "lock". "lock", "stop" and raw moves cancel it.
 * The command characteristic notifies the reply and, when a move ends, its result, e.g.
 * "lock ok 640 ms (locked L=1 U=0)" or "unlock timeout 3000 ms (between L=0 U=0)".
 * The "Reed state" characteristic notifies on every reed change, e.g. "locked L=1 U=0".
 *
 * BLE is unauthenticated (no pairing): bench use only.
 *
 * Firmware updates go over BLE SMP (MCUboot); a new image confirms itself once the lock has
 * initialised.
 *
 * Shell (console through the on-board SAMD11 bridge): door <command>, same commands as BLE.
 * Off in prj.conf: its UART receiver stays on and costs more than everything else idle.
 * printk still goes to the console.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif
#if defined(CONFIG_BOOTLOADER_MCUBOOT)
#include <zephyr/dfu/mcuboot.h>
#endif

#include "lock.h"
#include "servo.h"
#include "servo_svc.h"

#define CMD_PULSE_CW_US  2000
#define CMD_PULSE_CCW_US 1000
#define CMD_DEFAULT_MS   2000
#define RELOCK_DELAY_S   30

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

static int parse_ms(const char *s, uint32_t def, uint32_t *ms)
{
	char *end;

	while (*s == ' ') {
		s++;
	}
	if (*s == '\0') {
		*ms = def;
		return 0;
	}
	*ms = strtoul(s, &end, 10);
	return (end == s || *ms == 0) ? -EINVAL : 0;
}

static void relock_handler(struct k_work *work)
{
	char status[64];
	int err;

	ARG_UNUSED(work);
	err = lock_close(LOCK_MOVE_DEFAULT_MS);
	if (err == -EALREADY) {
		snprintf(status, sizeof(status), "relock: already locked");
	} else if (err) {
		snprintf(status, sizeof(status), "relock failed: %d", err);
	} else {
		snprintf(status, sizeof(status), "relock: running, max %u ms", LOCK_MOVE_DEFAULT_MS);
	}
	printk("%s\n", status);
	servo_svc_status(status);
}

static K_WORK_DELAYABLE_DEFINE(relock_work, relock_handler);

static int door_cmd(const char *cmd, char *status, size_t status_len)
{
	uint32_t us;
	uint32_t ms;
	const char *rest;
	char *end;
	int err;

	if (!strcmp(cmd, "off") || !strcmp(cmd, "stop")) {
		k_work_cancel_delayable(&relock_work);
		snprintf(status, status_len, "stopped");
		return lock_stop();
	}
	if (!strcmp(cmd, "reeds")) {
		lock_reeds_str(status, status_len);
		return 0;
	}
	if (!strcmp(cmd, "relay on") || !strcmp(cmd, "relay off")) {
		snprintf(status, status_len, "%s", cmd);
		return lock_relay(cmd[7] == 'n');
	}

	if (!strncmp(cmd, "unlock", 6) || !strncmp(cmd, "lock", 4)) {
		bool close = cmd[0] == 'l';

		err = parse_ms(cmd + (close ? 4 : 6), LOCK_MOVE_DEFAULT_MS, &ms);
		if (!err) {
			err = close ? lock_close(ms) : lock_open(ms);
		}
		if (close) {
			k_work_cancel_delayable(&relock_work);
		} else if (!err || err == -EALREADY) {
			k_work_reschedule(&relock_work, K_SECONDS(RELOCK_DELAY_S));
		}
		if (err == -EALREADY) {
			snprintf(status, status_len, "already %s%s", close ? "locked" : "unlocked",
				 close ? "" : ", relock in " STRINGIFY(RELOCK_DELAY_S) " s");
		} else if (err) {
			snprintf(status, status_len, "err: bad \"%s\"", cmd);
		} else {
			snprintf(status, status_len, "%s: running, max %u ms%s",
				 close ? "lock" : "unlock", ms,
				 close ? "" : ", relock in " STRINGIFY(RELOCK_DELAY_S) " s");
		}
		return err == -EALREADY ? 0 : err;
	}

	if (!strncmp(cmd, "ccw", 3)) {
		us = CMD_PULSE_CCW_US;
		rest = cmd + 3;
	} else if (!strncmp(cmd, "cw", 2)) {
		us = CMD_PULSE_CW_US;
		rest = cmd + 2;
	} else {
		us = strtoul(cmd, &end, 10);
		rest = end;
		if (end == cmd) {
			snprintf(status, status_len, "err: unknown \"%s\"", cmd);
			return -EINVAL;
		}
	}

	err = parse_ms(rest, CMD_DEFAULT_MS, &ms);
	if (!err) {
		k_work_cancel_delayable(&relock_work);
		err = lock_raw(us, ms);
	}
	if (err) {
		snprintf(status, status_len, "err: bad \"%s\"", cmd);
		return err;
	}
	snprintf(status, status_len, "%u us %u ms", us, ms);
	return 0;
}

#if defined(CONFIG_SHELL)
static int cmd_door(const struct shell *sh, size_t argc, char **argv)
{
	char cmd[32] = "";
	char status[64];
	int err;

	for (size_t i = 1; i < argc; i++) {
		if (i > 1) {
			strncat(cmd, " ", sizeof(cmd) - strlen(cmd) - 1);
		}
		strncat(cmd, argv[i], sizeof(cmd) - strlen(cmd) - 1);
	}
	err = door_cmd(cmd, status, sizeof(status));
	servo_svc_status(status);
	if (err) {
		shell_error(sh, "%s", status);
	} else {
		shell_print(sh, "%s", status);
	}
	return err;
}

SHELL_CMD_ARG_REGISTER(door, NULL,
		       "door lock|unlock [ms] | cw|ccw|<us> [ms] | stop | relay on|off | reeds | tag",
		       cmd_door, 2, 2);
#endif

static void on_reeds(const char *reeds)
{
	servo_svc_reeds(reeds);
}

static void on_result(const char *result)
{
	servo_svc_status(result);
}

static void confirm_image(void)
{
#if defined(CONFIG_BOOTLOADER_MCUBOOT)
	if (!boot_is_img_confirmed()) {
		int err = boot_write_img_confirmed();

		printk("image %s\n", err ? "confirm failed" : "confirmed");
	}
#endif
}

int main(void)
{
	int err;

	printk("servo_confirm (door test) on %s\n", CONFIG_BOARD_TARGET);

	err = servo_init();
	if (err) {
		return 0;
	}

	err = servo_svc_init(door_cmd);
	if (err) {
		printk("BLE unavailable (%d)\n", err);
	}

	err = lock_init(on_reeds, on_result);
	if (err) {
		printk("lock_init failed: %d\n", err);
		return 0;
	}
	confirm_image();

	if (gpio_is_ready_dt(&led)) {
		gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	}
	while (1) {
		gpio_pin_toggle_dt(&led);
		k_msleep(500);
	}
	return 0;
}
