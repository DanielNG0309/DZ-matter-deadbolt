/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include "app_task.h"
#include "battery.h"
#ifdef CONFIG_LOCK_POWER_STEPS
#include "power_steps.h"
#endif
#include "bolt_lock_manager.h"
#include "clusters/identify.h"
#ifdef CONFIG_LOCK_DOOR_LINK
#include "door_link.h"
#endif
#ifdef CONFIG_MCUMGR_GRP_OS_RESET_HOOK
#include "smp_reset_guard.h"
#endif

#include "app/matter_init.h"
#include "app/task_executor.h"

#ifdef CONFIG_DOOR_LOCK_DFU_SMP_SERVICE
#include <dfu_smp_service/dfu_smp_service.h>
#endif // CONFIG_DOOR_LOCK_DFU_SMP_SERVICE

#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
#include "ble_fallback.h"
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE

#include <app-common/zap-generated/attributes/Accessors.h>
#include <app/clusters/door-lock-server/door-lock-server.h>
#include <app/server/Server.h>
#include <platform/CHIPDeviceLayer.h>
#include <setup_payload/OnboardingCodesUtil.h>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

using namespace ::chip;
using namespace ::chip::app;
using namespace ::chip::DeviceLayer;

namespace {
constexpr EndpointId kLockEndpointId = 1;

#if defined(CONFIG_DOOR_LOCK_NUS_SERVICE) || defined(CONFIG_DOOR_LOCK_DFU_SMP_SERVICE)

/* NUS (the BLE fallback) above SMP: the arbiter only advertises the top request, and NUS only
 * runs while Home can't reach the lock.
 */
enum class AdvertisingPriority : uint8_t {
	NUS = CHIP_DEVICE_BLE_ADVERTISING_PRIORITY + 1,
	DFU_SMP,
};

/* 5-5.2 s (units of 0.625 ms): SMP only needs to be found for an update, and it advertises
 * all the time on the XIAO. At 1-1.2 s it cost ~10 uA of the idle floor (PPK2, 2026-10-29).
 */
constexpr uint16_t kAdvertisingIntervalMin{ 8000 };
constexpr uint16_t kAdvertisingIntervalMax{ 8320 };

#endif // CONFIG_DOOR_LOCK_NUS_SERVICE || CONFIG_DOOR_LOCK_DFU_SMP_SERVICE

#define APPLICATION_BUTTON_MASK DK_BTN2_MSK
#define DFU_SMP_BUTTON_MASK DK_BTN3_MSK

#ifndef CONFIG_CHIP_FACTORY_RESET_ERASE_SETTINGS
void AppFactoryResetHandler(const ChipDeviceEvent *event, intptr_t /* unused */)
{
	switch (event->Type) {
	case DeviceEventType::kFactoryReset:
		BoltLockMgr().FactoryReset();
		break;
	default:
		break;
	}
}
#endif

/* Battery lock: an LED costs mA against a ~12 uA idle budget. No lock-state LED, and the status
 * LED (blue, LED1) only blinks while the commissioning window is open, so a short press of the
 * button shows it worked. Replaces Nrf::Board::DefaultMatterEventHandler, which keeps LED1
 * solid on once the lock is on Thread.
 */
void StatusLedEventHandler(const ChipDeviceEvent * /* event */, intptr_t /* unused */)
{
	Nrf::LEDWidget &led = Nrf::GetBoard().GetLED(Nrf::DeviceLeds::LED1);

	if (!Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen()) {
		led.Set(false);
	} else if (ConnectivityMgr().NumBLEConnections() != 0) {
		led.Blink(100, 100);
	} else {
		led.Blink(50, 950);
	}
}

/* Identify blinks LED2; leave it off afterwards. */
Nrf::Matter::IdentifyCluster sIdentifyCluster(kLockEndpointId, false, []() {
	Nrf::PostTask([] { Nrf::GetBoard().GetLED(Nrf::DeviceLeds::LED2).Set(false); });
});
} /* namespace */

void AppTask::ButtonEventHandler(Nrf::ButtonState state, Nrf::ButtonMask hasChanged)
{
	if ((APPLICATION_BUTTON_MASK & hasChanged) & state) {
		Nrf::PostTask([] { LockActionEventHandler(); });
	}

#ifdef CONFIG_DOOR_LOCK_DFU_SMP_SERVICE
	if ((DFU_SMP_BUTTON_MASK & hasChanged) & state) {
		Nrf::PostTask([] { DfuSmpActionEventHandler(); });
	}
#endif // CONFIG_DOOR_LOCK_DFU_SMP_SERVICE
}

void AppTask::LockActionEventHandler()
{
	if (BoltLockMgr().IsLocked()) {
		BoltLockMgr().Unlock(BoltLockManager::OperationSource::kButton);
	} else {
		BoltLockMgr().Lock(BoltLockManager::OperationSource::kButton);
	}
}

#ifdef CONFIG_DOOR_LOCK_DFU_SMP_SERVICE
void AppTask::DfuSmpActionEventHandler()
{
	DoorLock::DfuSmpService::Toggle();
}
#endif // CONFIG_DOOR_LOCK_DFU_SMP_SERVICE

void AppTask::LockStateChanged(const BoltLockManager::StateData &stateData)
{
	switch (stateData.mState) {
	case BoltLockManager::State::kLockingInitiated:
		LOG_INF("Lock action initiated");
#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
		BleFallback::Notify("locking");
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE
		break;
	case BoltLockManager::State::kLockingCompleted:
		LOG_INF("Lock action completed");
#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
		BleFallback::Notify("locked");
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE
		break;
	case BoltLockManager::State::kUnlockingInitiated:
		LOG_INF("Unlock action initiated");
#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
		BleFallback::Notify("unlocking");
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE
		break;
	case BoltLockManager::State::kUnlockingCompleted:
		LOG_INF("Unlock action completed");
#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
		BleFallback::Notify("unlocked");
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE
		break;
	case BoltLockManager::State::kNotFullyLocked:
		LOG_WRN("Bolt between the reeds");
#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
		BleFallback::Notify("not fully locked");
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE
		break;
	}

	/* Handle changing attribute state in the application */
	Instance().UpdateClusterState(stateData);
}

void AppTask::UpdateClusterState(const BoltLockManager::StateData &stateData)
{
	BoltLockManager::StateData *stateDataCopy = Platform::New<BoltLockManager::StateData>(stateData);

	if (stateDataCopy == nullptr) {
		LOG_ERR("Failed to allocate memory for BoltLockManager::StateData");
		return;
	}

	CHIP_ERROR err = SystemLayer().ScheduleLambda([stateDataCopy]() {
		UpdateClusterStateHandler(*stateDataCopy);
		Platform::Delete(stateDataCopy);
	});

	if (err != CHIP_NO_ERROR) {
		LOG_ERR("Failed to schedule lambda: %" CHIP_ERROR_FORMAT, err.Format());
		Platform::Delete(stateDataCopy);
	}
}

void AppTask::ReportJammed()
{
	/* Scheduled after the LockState update, so controllers see NotFullyLocked first. */
	CHIP_ERROR err = SystemLayer().ScheduleLambda([] {
		DoorLockServer::Instance().SendLockAlarmEvent(kLockEndpointId, AlarmCodeEnum::kLockJammed);
	});

	if (err != CHIP_NO_ERROR) {
		LOG_ERR("Failed to schedule LockJammed: %" CHIP_ERROR_FORMAT, err.Format());
	}
}

void AppTask::UpdateClusterStateHandler(const BoltLockManager::StateData &stateData)
{
	using namespace chip::app::Clusters::DoorLock::Attributes;

	DlLockState newLockState;

	switch (stateData.mState) {
	case BoltLockManager::State::kLockingCompleted:
		newLockState = DlLockState::kLocked;
		break;
	case BoltLockManager::State::kUnlockingCompleted:
		newLockState = DlLockState::kUnlocked;
		break;
	default:
		newLockState = DlLockState::kNotFullyLocked;
		break;
	}

	Nullable<DlLockState> currentLockState;
	LockState::Get(kLockEndpointId, currentLockState);

	if (currentLockState.IsNull()) {
		/* Initialize lock state with start value, but not invoke lock/unlock. */
		LockState::Set(kLockEndpointId, newLockState);
	} else {
		LOG_INF("Updating LockState attribute");

		Nullable<uint16_t> userIndex;
		Nullable<List<const LockOpCredentials>> credentials;
#ifdef CONFIG_LOCK_PASS_CREDENTIALS_TO_SET_LOCK_STATE
		List<const LockOpCredentials> credentialList;
#endif

		if (!stateData.mValidateCredentialResult.IsNull()) {
			userIndex = { stateData.mValidateCredentialResult.Value().mUserIndex };

#ifdef CONFIG_LOCK_PASS_CREDENTIALS_TO_SET_LOCK_STATE
			/* `DoorLockServer::SetLockState` exptects list of `LockOpCredentials`,
			   however in case of PIN validation it makes no sense to have more than one
			   credential corresponding to validation result. For simplicity we wrap single
			   credential in list here. */
			credentialList = { &stateData.mValidateCredentialResult.Value().mCredential, 1 };
			credentials = { credentialList };
#endif
		}

		if (!DoorLockServer::Instance().SetLockState(kLockEndpointId, newLockState, stateData.mSource,
							     userIndex, credentials, stateData.mFabricIdx,
							     stateData.mNodeId)) {
			LOG_ERR("Failed to update LockState attribute");
		}
	}
}

#ifdef CONFIG_MATTER_TEST_EVENT_TRIGGERS
CHIP_ERROR AppTask::DoorLockJammedEventCallback(Nrf::Matter::TestEventTrigger::TriggerValue)
{
	VerifyOrReturnError(DoorLockServer::Instance().SendLockAlarmEvent(kLockEndpointId, AlarmCodeEnum::kLockJammed),
			    CHIP_ERROR_INTERNAL);
	LOG_ERR("Event Trigger: Doorlock jammed.");
	return CHIP_NO_ERROR;
}
#endif

CHIP_ERROR AppTask::Init()
{
	Nrf::Matter::InitData initData{};

#ifdef CONFIG_DOOR_LOCK_DFU_SMP_SERVICE
	initData.mPostServerInitClbk = []() {
		DoorLock::DfuSmpService::Init(to_underlying(AdvertisingPriority::DFU_SMP), kAdvertisingIntervalMin,
					      kAdvertisingIntervalMax);
		DoorLock::DfuSmpService::ConfirmNewImage();
#ifdef CONFIG_MCUMGR_GRP_OS_RESET_HOOK
		SmpResetGuard::Init();
#endif
		/* No DFU button on the XIAO: keep SMP reachable so every later update goes over BLE. */
		if (!DoorLock::DfuSmpService::IsSmpEnabled()) {
			DoorLock::DfuSmpService::Toggle();
		}
		return CHIP_NO_ERROR;
	};
#endif // CONFIG_DOOR_LOCK_DFU_SMP_SERVICE

	/* Initialize Matter stack */
	ReturnErrorOnFailure(Nrf::Matter::PrepareServer(initData));

	if (!Nrf::GetBoard().Init(ButtonEventHandler)) {
		LOG_ERR("User interface initialization failed.");
		return CHIP_ERROR_INCORRECT_STATE;
	}

	/* Status LED only while commissioning (see StatusLedEventHandler). */
	ReturnErrorOnFailure(Nrf::Matter::RegisterEventHandler(StatusLedEventHandler, 0));

#ifndef CONFIG_CHIP_FACTORY_RESET_ERASE_SETTINGS
	/* Register factory reset event handler.
	 * With this configuration we have to manually clean up the storage,
	 * as whole settings partition won't be erased.
	 * */
	ReturnErrorOnFailure(Nrf::Matter::RegisterEventHandler(AppFactoryResetHandler, 0));
#endif

	/* Initialize lock manager */
	BoltLockMgr().Init(LockStateChanged);

	/* Battery reports (Power Source cluster); the lock works without them. */
	Battery::Init();
#ifdef CONFIG_LOCK_POWER_STEPS
	PowerSteps::Start();
#endif

	/* Register Door Lock test event trigger */
#ifdef CONFIG_MATTER_TEST_EVENT_TRIGGERS
	ReturnErrorOnFailure(Nrf::Matter::TestEventTrigger::Instance().RegisterTestEventTrigger(
		kDoorLockJammedEventTriggerId,
		Nrf::Matter::TestEventTrigger::EventTrigger{ 0, DoorLockJammedEventCallback }));
#endif

	ReturnErrorOnFailure(Nrf::Matter::StartServer());

#ifdef CONFIG_LOCK_DOOR_LINK
	/* The Thread stack only exists from here on. */
	DoorLink::Init();
#endif

#ifdef CONFIG_DOOR_LOCK_NUS_SERVICE
	BleFallback::Init(to_underlying(AdvertisingPriority::NUS));
#endif // CONFIG_DOOR_LOCK_NUS_SERVICE

	return CHIP_NO_ERROR;
}

CHIP_ERROR AppTask::StartApp()
{
	ReturnErrorOnFailure(Init());

	while (true) {
		Nrf::DispatchNextTask();
	}

	return CHIP_NO_ERROR;
}
