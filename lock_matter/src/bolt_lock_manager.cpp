/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include "bolt_lock_manager.h"
#include "app/task_executor.h"

#include "app_task.h"
#include "battery.h"

#include "lock.h"
#include "servo.h"

#include <memfault/metrics/metrics.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

using namespace chip;

BoltLockManager BoltLockManager::sLock;

namespace {
BoltLockManager::State StateFromReeds()
{
	switch (lock_position()) {
	case LOCK_POS_LOCKED:
		return BoltLockManager::State::kLockingCompleted;
	case LOCK_POS_UNLOCKED:
		return BoltLockManager::State::kUnlockingCompleted;
	default:
		return BoltLockManager::State::kNotFullyLocked;
	}
}

/* Start of the running move, for the lock_move_ms_total metric. */
int64_t sMoveStartMs;

void MoveStarted()
{
	sMoveStartMs = k_uptime_get();
}

void MoveEnded(bool jammed)
{
	const uint32_t ms = static_cast<uint32_t>(k_uptime_get() - sMoveStartMs);

	Battery::NoteMove(ms);
	MEMFAULT_METRIC_ADD(lock_move_ms_total, ms);
	MEMFAULT_METRIC_ADD(lock_moves, 1);
	if (jammed) {
		MEMFAULT_METRIC_ADD(lock_jams, 1);
	}
}
} /* namespace */

void BoltLockManager::Init(StateChangeCallback callback)
{
	mStateChangeCallback = callback;

	AccessMgr::Instance().Init();

	/* The servo (PWM21 on D3) and the relay (D10) move the bolt; the reeds (D1 locked,
	 * D2 unlocked) give its position. A move stops after CONFIG_LOCK_MOVE_TIMEOUT_MS. lock.c reports reed changes and move results on the
	 * system workqueue.
	 */
	if (servo_init() != 0 || lock_init(OnReeds, OnMoveResult) != 0) {
		LOG_ERR("Lock hardware init failed");
	}

	/* Start from the reeds, not the sample's assumed Locked. */
	mStateData = { StateFromReeds(), OperationSource::kUnspecified, {}, {}, {} };
	if (mStateChangeCallback != nullptr) {
		mStateChangeCallback(mStateData);
	}
}

void BoltLockManager::OnReeds(const char *reeds)
{
	ARG_UNUSED(reeds);
	Nrf::PostTask([] { BoltLockMgr().SyncToReeds(); });
}

void BoltLockManager::OnMoveResult(const char *result)
{
	LOG_INF("Move: %s", result);
	Nrf::PostTask([] { BoltLockMgr().SyncToReeds(); });
}

/* Runs on the app task after a reed change or the end of a move. While a move runs, the reeds
 * only pass through; the move's end settles the state. A change with no move running is a
 * hand turn (source Manual).
 */
void BoltLockManager::SyncToReeds()
{
	VerifyOrReturn(!lock_moving());

	const State state = StateFromReeds();
	const bool moved = mStateData.mState == State::kLockingInitiated ||
			   mStateData.mState == State::kUnlockingInitiated;

	if (moved) {
		const State target = mStateData.mState == State::kLockingInitiated ? State::kLockingCompleted :
										     State::kUnlockingCompleted;

		/* Keep the source, fabric and user of the command that started the move. */
		SetState(state);
		MoveEnded(state != target);

		/* The move timed out or ended with both reeds closed; lock.c has already stopped
		 * the servo and the relay. Raise LockJammed and don't retry: the next command or
		 * the auto-relock tries again.
		 */
		if (state != target) {
			LOG_ERR("Bolt jammed");
			AppTask::ReportJammed();
		}
	} else if (state != mStateData.mState) {
		MEMFAULT_METRIC_ADD(lock_manual_turns, 1);
		SetStateData({ state, OperationSource::kManual, {}, {}, {} });
	}
}

bool BoltLockManager::GetUser(uint16_t userIndex, EmberAfPluginDoorLockUserInfo &user)
{
	return AccessMgr::Instance().GetUserInfo(userIndex, user);
}

bool BoltLockManager::SetUser(uint16_t userIndex, FabricIndex creator, FabricIndex modifier, const CharSpan &userName,
			      uint32_t uniqueId, UserStatusEnum userStatus, UserTypeEnum userType,
			      CredentialRuleEnum credentialRule, const CredentialStruct *credentials,
			      size_t totalCredentials)
{
	return AccessMgr::Instance().SetUser(userIndex, creator, modifier, userName, uniqueId, userStatus, userType,
					     credentialRule, credentials, totalCredentials);
}

bool BoltLockManager::GetCredential(uint16_t credentialIndex, CredentialTypeEnum credentialType,
				    EmberAfPluginDoorLockCredentialInfo &credential)
{
	return AccessMgr::Instance().GetCredential(credentialIndex, credentialType, credential);
}

bool BoltLockManager::SetCredential(uint16_t credentialIndex, FabricIndex creator, FabricIndex modifier,
				    DlCredentialStatus credentialStatus, CredentialTypeEnum credentialType,
				    const ByteSpan &secret)
{
	return AccessMgr::Instance().SetCredential(credentialIndex, creator, modifier, credentialStatus, credentialType,
						   secret);
}

#ifdef CONFIG_DOOR_LOCK_MATTER_ACCESS_SCHEDULES

DlStatus BoltLockManager::GetWeekDaySchedule(uint8_t weekdayIndex, uint16_t userIndex,
					     EmberAfPluginDoorLockWeekDaySchedule &schedule)
{
	return AccessMgr::Instance().GetWeekDaySchedule(weekdayIndex, userIndex, schedule);
}

DlStatus BoltLockManager::SetWeekDaySchedule(uint8_t weekdayIndex, uint16_t userIndex, DlScheduleStatus status,
					     DaysMaskMap daysMask, uint8_t startHour, uint8_t startMinute,
					     uint8_t endHour, uint8_t endMinute)
{
	return AccessMgr::Instance().SetWeekDaySchedule(weekdayIndex, userIndex, status, daysMask, startHour,
							startMinute, endHour, endMinute);
}

DlStatus BoltLockManager::GetYearDaySchedule(uint8_t yearDayIndex, uint16_t userIndex,
					     EmberAfPluginDoorLockYearDaySchedule &schedule)
{
	return AccessMgr::Instance().GetYearDaySchedule(yearDayIndex, userIndex, schedule);
}

DlStatus BoltLockManager::SetYearDaySchedule(uint8_t yeardayIndex, uint16_t userIndex, DlScheduleStatus status,
					     uint32_t localStartTime, uint32_t localEndTime)
{
	return AccessMgr::Instance().SetYearDaySchedule(yeardayIndex, userIndex, status, localStartTime, localEndTime);
}

DlStatus BoltLockManager::GetHolidaySchedule(uint8_t holidayIndex, EmberAfPluginDoorLockHolidaySchedule &schedule)
{
	return AccessMgr::Instance().GetHolidaySchedule(holidayIndex, schedule);
}

DlStatus BoltLockManager::SetHolidaySchedule(uint8_t holidayIndex, DlScheduleStatus status, uint32_t localStartTime,
					     uint32_t localEndTime, OperatingModeEnum operatingMode)
{
	return AccessMgr::Instance().SetHolidaySchedule(holidayIndex, status, localStartTime, localEndTime,
							operatingMode);
}

#endif /* CONFIG_DOOR_LOCK_MATTER_ACCESS_SCHEDULES */

bool BoltLockManager::ValidateCredential(CredentialTypeEnum credentialType, const chip::ByteSpan &secret,
					 OperationErrorEnum &error, Nullable<ValidateCredentialResult> &result)
{
	return AccessMgr::Instance().ValidateCredential(credentialType, secret, error, result);
}

#ifdef CONFIG_DOOR_LOCK_MATTER_ACCESS_CREDENTIAL_TYPES_PIN

void BoltLockManager::SetRequirePIN(bool require)
{
	return AccessMgr::Instance().SetRequirePIN(require);
}
bool BoltLockManager::GetRequirePIN()
{
	return AccessMgr::Instance().GetRequirePIN();
}

#endif // CONFIG_DOOR_LOCK_MATTER_ACCESS_CREDENTIAL_TYPES_PIN

void BoltLockManager::Lock(const OperationSource source, const Nullable<chip::FabricIndex> &fabricIdx,
			   const Nullable<chip::NodeId> &nodeId,
			   const Nullable<ValidateCredentialResult> &validateCredentialResult)
{
	VerifyOrReturn(mStateData.mState != State::kLockingCompleted);
	StateData newStateData{ State::kLockingInitiated, source, fabricIdx, nodeId, validateCredentialResult };
	SetStateData(newStateData);

	MoveStarted();
	const int err = lock_close(CONFIG_LOCK_MOVE_TIMEOUT_MS);

	if (err) {
		/* -EALREADY: the LOCKED reed is already closed. */
		LOG_INF("Lock move not started: %d", err);
		SyncToReeds();
	}
}

void BoltLockManager::Unlock(const OperationSource source, const Nullable<chip::FabricIndex> &fabricIdx,
			     const Nullable<chip::NodeId> &nodeId,
			     const Nullable<ValidateCredentialResult> &validateCredentialResult)
{
	VerifyOrReturn(mStateData.mState != State::kUnlockingCompleted);
	StateData newStateData{ State::kUnlockingInitiated, source, fabricIdx, nodeId, validateCredentialResult };
	SetStateData(newStateData);

	MoveStarted();
	const int err = lock_open(CONFIG_LOCK_MOVE_TIMEOUT_MS);

	if (err) {
		/* -EALREADY: the UNLOCKED reed is already closed. */
		LOG_INF("Unlock move not started: %d", err);
		SyncToReeds();
	}
}

void BoltLockManager::SetState(State state)
{
	mStateData.mState = state;

	if (mStateChangeCallback != nullptr) {
		mStateChangeCallback(mStateData);
	}
}

void BoltLockManager::SetStateData(const StateData &stateData)
{
	mStateData = stateData;

	if (mStateChangeCallback != nullptr) {
		mStateChangeCallback(mStateData);
	}
}

void BoltLockManager::FactoryReset()
{
	AccessMgr::Instance().FactoryReset();
}
