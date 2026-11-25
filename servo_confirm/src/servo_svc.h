#ifndef SERVO_SVC_H_
#define SERVO_SVC_H_

#include <stddef.h>

/* Service: c0de0001-5e7a-4b1c-9d3e-2f6a8b4c1d00
 * Command: c0de0002-5e7a-4b1c-9d3e-2f6a8b4c1d00 (write, write w/o response, read, notify)
 * Reeds:   c0de0003-5e7a-4b1c-9d3e-2f6a8b4c1d00 (read, notify)
 */
#define BT_UUID_SERVO_SVC_VAL \
	BT_UUID_128_ENCODE(0xc0de0001, 0x5e7a, 0x4b1c, 0x9d3e, 0x2f6a8b4c1d00)
#define BT_UUID_SERVO_CMD_VAL \
	BT_UUID_128_ENCODE(0xc0de0002, 0x5e7a, 0x4b1c, 0x9d3e, 0x2f6a8b4c1d00)
#define BT_UUID_SERVO_REEDS_VAL \
	BT_UUID_128_ENCODE(0xc0de0003, 0x5e7a, 0x4b1c, 0x9d3e, 0x2f6a8b4c1d00)

/* Called from the BT RX thread with a NUL-terminated command; must not block.
 * Writes the reply (shown when the characteristic is read) into status.
 */
typedef int (*servo_svc_cmd_cb)(const char *cmd, char *status, size_t status_len);

int servo_svc_init(servo_svc_cmd_cb cb);

/* Set the command characteristic's text (a reply or move result) and notify it. */
void servo_svc_status(const char *text);

/* Set the reed state text and notify it. */
void servo_svc_reeds(const char *text);

#endif /* SERVO_SVC_H_ */
