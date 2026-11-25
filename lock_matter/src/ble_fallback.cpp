/*
 * When the Thread network has had no border router for CONFIG_LOCK_BLE_FALLBACK_DELAY_S (lock
 * detached, or the hub gone from the mesh), Home can't reach the lock. The lock then advertises
 * the Nordic UART Service (the add-on's nus_service) as "MatterLock" and takes "Lock" and
 * "Unlock" from a phone paired with the fixed passkey CONFIG_LOCK_BLE_PASSKEY, e.g. from the UART
 * screen of nRF Toolbox. It stops again once a border router is back.
 *
 * Pairing is LE Secure Connections only, without bonding, so the phone asks for the passkey at
 * every connection. It is refused while the fallback is off, so the passkey can't be probed while
 * Home works. A fixed passkey gives away about one bit per failed pairing, so after
 * kMaxFailures failures pairing is refused for a while, doubling each time up to 8 h. The failure
 * count and the level are kept in settings: a reboot restarts the current lockout instead of
 * clearing it. While the fallback runs, a link that hasn't started pairing within kPairTimeout is
 * dropped, so a stray connection can't hold the lock's only BLE link (SMP DFU and Memfault uploads
 * included: they wait until Thread is back).
 */

#include "ble_fallback.h"

#include "app/matter_event_handler.h"
#include "app/task_executor.h"
#include "bolt_lock_manager.h"

#include <memfault/core/trace_event.h>
#include <nus_service/nus_service.h>
#include <platform/CHIPDeviceLayer.h>

#include <openthread/dataset.h>
#include <openthread/netdata.h>
#include <openthread/thread.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <atomic>
#include <cstring>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

using namespace ::chip;
using namespace ::chip::DeviceLayer;

namespace {
/* 1-1.2 s (units of 0.625 ms): only while the fallback is on, and someone is waiting at the door. */
constexpr uint16_t kAdvertisingIntervalMin{ 1600 };
constexpr uint16_t kAdvertisingIntervalMax{ 1920 };

constexpr uint8_t kMaxFailures = 3;
constexpr int64_t kLockoutBaseMs = 15 * 60 * 1000;
constexpr uint8_t kMaxLockoutShift = 5; /* 15 min << 5 = 8 h */
constexpr char kLockoutKey[] = "blefb/lock";

/* Retry when NUS can't start yet (a phone is connected, or the start failed). */
constexpr k_timeout_t kRetry = K_SECONDS(5);
/* Re-post Activate in case the app task queue dropped it. */
constexpr k_timeout_t kRecheck = K_SECONDS(60);
constexpr k_timeout_t kPairTimeout = K_SECONDS(30);

struct LockoutState {
	uint8_t mLevel;
	uint8_t mFailures;
};

uint8_t sAdvertisingPriority;
/* sActive: NUS started. sDown: no border router at the last check. sStale: a failed NUS start may
 * have left its request in the advertising arbiter, to be cleaned up by a later start + stop.
 */
std::atomic<bool> sActive;
std::atomic<bool> sDown;
std::atomic<bool> sStale;
k_work_delayable sDownWork;
k_work_delayable sPairTimeoutWork;

/* Bluetooth RX thread only, after Init. */
LockoutState sLockout;
int64_t sLockoutUntilMs;

/* Lock and unlock from the app task, like the other sources. */
void OnLockCommand(void * /* context */)
{
	Nrf::PostTask([] {
		LOG_INF("BLE fallback: lock");
		BoltLockMgr().Lock(BoltLockManager::OperationSource::kProprietaryRemote);
	});
}

void OnUnlockCommand(void * /* context */)
{
	Nrf::PostTask([] {
		LOG_INF("BLE fallback: unlock");
		BoltLockMgr().Unlock(BoltLockManager::OperationSource::kProprietaryRemote);
	});
}

/* Any on-mesh prefix or external route in the network data comes from a border router. A detached
 * lock has no network data at all. A lock with no Thread network configured (not commissioned, or
 * factory reset) counts as having one: the fallback is for a lock that Home normally reaches, and
 * it would get in the way of commissioning over BLE.
 */
bool HasBorderRouter()
{
	bool found = false;

	ThreadStackMgr().LockThreadStack();
	otInstance *instance = ThreadStackMgrImpl().OTInstance();

	if (!otDatasetIsCommissioned(instance)) {
		found = true;
	} else if (otThreadGetDeviceRole(instance) >= OT_DEVICE_ROLE_CHILD) {
		otNetworkDataIterator iterator = OT_NETWORK_DATA_ITERATOR_INIT;
		otBorderRouterConfig prefix;
		otExternalRouteConfig route;

		found = otNetDataGetNextOnMeshPrefix(instance, &iterator, &prefix) == OT_ERROR_NONE;
		iterator = OT_NETWORK_DATA_ITERATOR_INIT;
		found = found || otNetDataGetNextRoute(instance, &iterator, &route) == OT_ERROR_NONE;
	}

	ThreadStackMgr().UnlockThreadStack();
	return found;
}

/* Connectable advertising keeps a placeholder conn object (BT_CONN_ADV_CONNECTABLE) that
 * bt_conn_foreach also returns, so only count links that are really up.
 */
bool IsConnected(bt_conn *conn)
{
	bt_conn_info info;

	return bt_conn_get_info(conn, &info) == 0 && info.state == BT_CONN_STATE_CONNECTED;
}

bool AnyConnection()
{
	int count = 0;

	bt_conn_foreach(
		BT_CONN_TYPE_LE,
		[](bt_conn *conn, void *data) {
			if (IsConnected(conn)) {
				++*static_cast<int *>(data);
			}
		},
		&count);
	return count != 0;
}

/* App task. */
void Evaluate()
{
	const bool down = !HasBorderRouter();

	sDown = down;

	if (!down) {
		if (sActive) {
			sActive = false;
			DoorLock::NUSService::Stop();
			LOG_INF("BLE fallback off: border router back");
		}
		if (!sStale) {
			k_work_cancel_delayable(&sDownWork);
		}
		return;
	}

	if (!sActive && !k_work_delayable_is_pending(&sDownWork)) {
		k_work_schedule(&sDownWork, K_SECONDS(CONFIG_LOCK_BLE_FALLBACK_DELAY_S));
	}
}

/* App task, CONFIG_LOCK_BLE_FALLBACK_DELAY_S after the border router went (and on retries). */
void Activate()
{
	if (sActive) {
		return;
	}

	const bool wanted = !HasBorderRouter();

	sDown = wanted;

	if (!wanted && !sStale) {
		return;
	}

	/* With BT_MAX_CONN=1 the arbiter can't start advertising while a link is up, and the add-on
	 * would leave its request behind.
	 */
	if (AnyConnection()) {
		k_work_reschedule(&sDownWork, kRetry);
		return;
	}

	/* A start re-inserts the same arbiter request, so a retry after a failure is safe. */
	const int err = DoorLock::NUSService::Start(sAdvertisingPriority, kAdvertisingIntervalMin,
						    kAdvertisingIntervalMax);

	if (err) {
		LOG_ERR("BLE fallback: NUS start failed (%d), retrying", err);
		sStale = true;
		k_work_reschedule(&sDownWork, kRetry);
		return;
	}

	sStale = false;
	sActive = true;

	if (!wanted) {
		/* Only here to clear a stale request: the border router is back. */
		sActive = false;
		DoorLock::NUSService::Stop();
		return;
	}

	LOG_INF("BLE fallback on: no border router for %d s", CONFIG_LOCK_BLE_FALLBACK_DELAY_S);
}

/* System workqueue. */
void DownWorkHandler(k_work * /* work */)
{
	if (sActive || (!sDown && !sStale)) {
		return;
	}

	Nrf::PostTask([] { Activate(); });
	k_work_schedule(&sDownWork, kRecheck);
}

/* System workqueue: drop links that never paired, so the owner can connect. */
void PairTimeoutHandler(k_work * /* work */)
{
	if (!sActive) {
		return;
	}

	bt_conn_foreach(
		BT_CONN_TYPE_LE,
		[](bt_conn *conn, void *) {
			if (IsConnected(conn) && bt_conn_get_security(conn) < BT_SECURITY_L3) {
				bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
			}
		},
		nullptr);
}

void Connected(bt_conn * /* conn */, uint8_t err)
{
	if (!err && sActive) {
		k_work_reschedule(&sPairTimeoutWork, kPairTimeout);
	}
}

BT_CONN_CB_DEFINE(ble_fallback_conn_callbacks) = {
	.connected = Connected,
};

/* Matter thread. */
void MatterEventHandler(const ChipDeviceEvent *event, intptr_t /* arg */)
{
	if (event->Type == DeviceEventType::kThreadStateChange ||
	    event->Type == DeviceEventType::kThreadConnectivityChange) {
		Nrf::PostTask([] { Evaluate(); });
	}
}

int64_t LockoutMs(uint8_t level)
{
	return kLockoutBaseMs << MIN(level - 1, kMaxLockoutShift);
}

bool Refusing()
{
	return !sActive || (sLockoutUntilMs && k_uptime_get() < sLockoutUntilMs);
}

void SaveLockout(LockoutState state)
{
	Nrf::PostTask([state] {
		const int ret = settings_save_one(kLockoutKey, &state, sizeof(state));

		if (ret) {
			LOG_ERR("BLE fallback: lockout state not saved: %d", ret);
		}
	});
}

enum bt_security_err PairingAccept(bt_conn * /* conn */, const bt_conn_pairing_feat * /* feat */)
{
	if (Refusing()) {
		LOG_WRN("BLE fallback: pairing refused");
		return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	}

	/* Pairing has started: the host's own 30 s SMP timeout covers it from here, so the owner
	 * isn't dropped while typing the passkey.
	 */
	k_work_cancel_delayable(&sPairTimeoutWork);
	return BT_SECURITY_ERR_SUCCESS;
}

/* Lets the host use the app passkey with this device as DisplayOnly: the phone types it in. */
void PasskeyDisplay(bt_conn * /* conn */, unsigned int /* passkey */)
{
}

uint32_t AppPasskey(bt_conn * /* conn */)
{
	return CONFIG_LOCK_BLE_PASSKEY;
}

void AuthCancel(bt_conn *conn)
{
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

void PairingComplete(bt_conn * /* conn */, bool /* bonded */)
{
	LOG_INF("BLE fallback: paired");
	sLockoutUntilMs = 0;
	if (sLockout.mLevel || sLockout.mFailures) {
		sLockout = {};
		SaveLockout(sLockout);
	}
}

/* Also called for a pairing that PairingAccept refused (the host reports it as unspecified), so
 * refusals are told apart by the same test, not by the reason. Every failure ends the link: the
 * NUS link would otherwise ask the phone to pair again at once.
 */
void PairingFailed(bt_conn *conn, bt_security_err reason)
{
	if (Refusing()) {
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	LOG_WRN("BLE fallback: pairing failed (%d)", reason);

	if (++sLockout.mFailures >= kMaxFailures) {
		sLockout.mFailures = 0;
		if (sLockout.mLevel < UINT8_MAX) {
			sLockout.mLevel++;
		}
		sLockoutUntilMs = k_uptime_get() + LockoutMs(sLockout.mLevel);
		LOG_WRN("BLE fallback: pairing locked out for %lld min", LockoutMs(sLockout.mLevel) / 60000);
	}

	SaveLockout(sLockout);
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

bt_conn_auth_cb sAuthCallbacks = {
	.pairing_accept = PairingAccept,
	.passkey_display = PasskeyDisplay,
	.cancel = AuthCancel,
	.app_passkey = AppPasskey,
};

bt_conn_auth_info_cb sAuthInfoCallbacks = {
	.pairing_complete = PairingComplete,
	.pairing_failed = PairingFailed,
};

int Setup()
{
	int err = bt_conn_auth_cb_register(&sAuthCallbacks);

	if (!err) {
		err = bt_conn_auth_info_cb_register(&sAuthInfoCallbacks);
	}

	if (!err) {
		err = DoorLock::NUSService::Init();
	}

	if (!err) {
		err = DoorLock::NUSService::RegisterCommand("Lock", OnLockCommand, nullptr);
	}

	if (!err) {
		err = DoorLock::NUSService::RegisterCommand("Unlock", OnUnlockCommand, nullptr);
	}

	if (!err && Nrf::Matter::RegisterEventHandler(MatterEventHandler, 0) != CHIP_NO_ERROR) {
		err = -EIO;
	}

	return err;
}
} /* namespace */

namespace BleFallback {

int Init(uint8_t advertisingPriority)
{
	sAdvertisingPriority = advertisingPriority;
	k_work_init_delayable(&sDownWork, DownWorkHandler);
	k_work_init_delayable(&sPairTimeoutWork, PairTimeoutHandler);

	if (settings_load_one(kLockoutKey, &sLockout, sizeof(sLockout)) != sizeof(sLockout)) {
		sLockout = {};
	}

	if (sLockout.mLevel) {
		sLockoutUntilMs = k_uptime_get() + LockoutMs(sLockout.mLevel);
	}

	const int err = Setup();

	if (err) {
		/* No logs on the door: Memfault is the only place this shows. */
		LOG_ERR("BLE fallback init failed: %d", err);
		MEMFAULT_TRACE_EVENT(BleFallbackInit);
		return err;
	}

	/* Nothing may change on a lock that never attaches, so check once now. */
	Nrf::PostTask([] { Evaluate(); });

	LOG_INF("BLE fallback ready, lockout level %u, failures %u", sLockout.mLevel, sLockout.mFailures);
	return 0;
}

void Notify(const char *text)
{
	if (sActive) {
		DoorLock::NUSService::Send(text, strlen(text));
	}
}

} /* namespace BleFallback */
