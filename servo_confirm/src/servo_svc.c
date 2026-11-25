#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "servo_svc.h"

#define CMD_MAX_LEN  32
#define TEXT_MAX_LEN 64
#define ADV_RETRY_MS 1000
/* Connectable advertising every 1-1.2 s: the bench GATT and SMP only need to be found, and
 * the 30-60 ms default was the largest idle cost after the shell.
 */
#define ADV_INT_MIN 0x0640
#define ADV_INT_MAX 0x0780

static servo_svc_cmd_cb cmd_cb;
static K_MUTEX_DEFINE(text_mutex);
static char status[TEXT_MAX_LEN] = "idle";
static char reeds[TEXT_MAX_LEN] = "unknown";

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_SERVO_SVC_VAL),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static ssize_t read_text(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			 uint16_t len, uint16_t offset)
{
	char copy[TEXT_MAX_LEN];

	k_mutex_lock(&text_mutex, K_FOREVER);
	strcpy(copy, attr->user_data);
	k_mutex_unlock(&text_mutex);
	return bt_gatt_attr_read(conn, attr, buf, len, offset, copy, strlen(copy));
}

static ssize_t write_cmd(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	char cmd[CMD_MAX_LEN];
	char reply[TEXT_MAX_LEN];
	int err;

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len == 0 || len >= sizeof(cmd)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	memcpy(cmd, buf, len);
	cmd[len] = '\0';

	err = cmd_cb(cmd, reply, sizeof(reply));
	servo_svc_status(reply);
	if (err) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	return len;
}

BT_GATT_SERVICE_DEFINE(servo_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(BT_UUID_SERVO_SVC_VAL)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(BT_UUID_SERVO_CMD_VAL),
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
			       read_text, write_cmd, status),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CUD("Servo command", BT_GATT_PERM_READ),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(BT_UUID_SERVO_REEDS_VAL),
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_READ,
			       read_text, NULL, reeds),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CUD("Reed state", BT_GATT_PERM_READ),
);

/* servo_svc.attrs indexes of the two characteristic values. */
#define ATTR_CMD   2
#define ATTR_REEDS 6

static void set_text(char *dst, const char *text, int attr)
{
	char copy[TEXT_MAX_LEN];

	k_mutex_lock(&text_mutex, K_FOREVER);
	strncpy(dst, text, TEXT_MAX_LEN - 1);
	dst[TEXT_MAX_LEN - 1] = '\0';
	strcpy(copy, dst);
	k_mutex_unlock(&text_mutex);

	/* Fails harmlessly when nobody is connected or subscribed. */
	bt_gatt_notify(NULL, &servo_svc.attrs[attr], copy, strlen(copy));
}

void servo_svc_status(const char *text)
{
	set_text(status, text, ATTR_CMD);
}

void servo_svc_reeds(const char *text)
{
	set_text(reeds, text, ATTR_REEDS);
}

static void adv_work_handler(struct k_work *work)
{
	const struct bt_le_adv_param param =
		BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONN, ADV_INT_MIN, ADV_INT_MAX, NULL);
	int err;

	err = bt_le_adv_start(&param, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	if (err && err != -EALREADY) {
		/* -ENOMEM: every connection object is in use by phones/PCs. Keep trying
		 * until one frees up; never stay silent.
		 */
		if (err != -ENOMEM) {
			printk("advertising start failed: %d, retrying\n", err);
		}
		k_work_reschedule(k_work_delayable_from_work(work), K_MSEC(ADV_RETRY_MS));
		return;
	}
	if (!err) {
		printk("advertising as \"%s\"\n", CONFIG_BT_DEVICE_NAME);
	}
}

static K_WORK_DELAYABLE_DEFINE(adv_work, adv_work_handler);

static void connected(struct bt_conn *conn, uint8_t err)
{
	ARG_UNUSED(conn);
	if (err) {
		printk("connection failed: 0x%02x\n", err);
		return;
	}
	printk("connected\n");
	/* A connection ends connectable advertising; restart it so the other slots stay
	 * reachable (it retries while every connection object is in use).
	 */
	k_work_reschedule(&adv_work, K_NO_WAIT);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	printk("disconnected: 0x%02x\n", reason);
}

static void recycled(void)
{
	/* Restarting advertising directly from this callback can deadlock. */
	k_work_reschedule(&adv_work, K_NO_WAIT);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

int servo_svc_init(servo_svc_cmd_cb cb)
{
	int err;

	if (cb == NULL) {
		return -EINVAL;
	}
	cmd_cb = cb;

	err = bt_enable(NULL);
	if (err) {
		printk("bt_enable failed: %d\n", err);
		return err;
	}
	k_work_reschedule(&adv_work, K_NO_WAIT);
	return 0;
}
