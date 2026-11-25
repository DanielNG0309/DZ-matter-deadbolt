#ifndef LOCK_H_
#define LOCK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOCK_MOVE_DEFAULT_MS 3000

/* Called (from the system workqueue) when the reed state changes or a move ends. */
typedef void (*lock_reed_cb)(const char *reeds);
typedef void (*lock_result_cb)(const char *result);

int lock_init(lock_reed_cb reed_cb, lock_result_cb result_cb);

/* Relay on, servo counter-clockwise until the LOCKED (closed position) reed closes, or
 * clockwise until the UNLOCKED (open position) reed closes. Stops after timeout_ms otherwise.
 * Non-blocking; the outcome is reported through result_cb.
 */
int lock_close(uint32_t timeout_ms);
int lock_open(uint32_t timeout_ms);

/* Relay on and run any pulse width for ms, ignoring the reeds. */
int lock_raw(uint32_t pulse_us, uint32_t ms);

/* Stop the servo and switch the relay off. */
int lock_stop(void);

int lock_relay(bool on);

/* Current reed state as text, e.g. "locked L=1 U=0". */
void lock_reeds_str(char *buf, size_t len);

enum lock_position {
	LOCK_POS_LOCKED,
	LOCK_POS_UNLOCKED,
	/* Neither reed closed. */
	LOCK_POS_BETWEEN,
	/* Both reeds closed, or a read failed. */
	LOCK_POS_FAULT,
};

/* Bolt position from the reeds. */
enum lock_position lock_position(void);

/* True while a lock/unlock/raw move is running. */
bool lock_moving(void);

#ifdef __cplusplus
}
#endif

#endif /* LOCK_H_ */
