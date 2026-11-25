#ifndef SERVO_H_
#define SERVO_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SERVO_PULSE_MIN_US 500
#define SERVO_PULSE_MAX_US 2500
#define SERVO_RUN_MAX_MS   10000

int servo_init(void);

/* Output pulse_us until ms elapses, then stop the signal. Non-blocking, safe from the BT RX
 * thread. ms is clamped to SERVO_RUN_MAX_MS so a lost link cannot leave the motor stalled.
 */
int servo_run(uint32_t pulse_us, uint32_t ms);

/* Stop the PWM signal (servo goes limp). */
int servo_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* SERVO_H_ */
