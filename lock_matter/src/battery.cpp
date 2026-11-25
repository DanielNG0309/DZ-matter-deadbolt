/*
 * Battery gauge: the nPM1300 charger measures the LiPo's voltage, current and temperature,
 * nRF Fuel Gauge turns them into a state of charge, and the result goes to the Matter Power
 * Source cluster on the lock endpoint and to Memfault. Based on
 * nrf/samples/pmic/native/npm13xx_fuel_gauge.
 */

#include "battery.h"

#include "lock.h"

#include <app-common/zap-generated/attributes/Accessors.h>
#include <app/clusters/power-source-server/power-source-server.h>
#include <platform/CHIPDeviceLayer.h>

#include <memfault/metrics/battery.h>
#include <memfault/metrics/metrics.h>
#include <memfault/metrics/platform/battery.h>

#include <nrf_fuel_gauge.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/npm13xx_charger.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>

#include <cmath>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

using namespace ::chip;
using namespace ::chip::app::Clusters;
using namespace ::chip::DeviceLayer;

namespace {
constexpr EndpointId kPowerSourceEndpointId = 1;
constexpr char kStateKey[] = "lock/fuel_gauge";

/* nPM1300 CHARGER.BCHGCHARGESTATUS bits */
constexpr int32_t kChgStatusComplete = BIT(1);
constexpr int32_t kChgStatusTrickle = BIT(2);
constexpr int32_t kChgStatusCc = BIT(3);
constexpr int32_t kChgStatusCv = BIT(4);

/* BatChargeLevel thresholds, % */
constexpr float kWarningSoc = 20.f;
constexpr float kCriticalSoc = 10.f;

/* Every attribute change is a report to Home, and a report wakes the SED's radio: send the
 * voltage only when it moved this much (the percentage only changes every 0.5 %).
 */
constexpr uint32_t kVoltageReportStepMv = 50;

/* BatPercentRemaining is in 0.5 % units. A SoC sitting on a rounding boundary (89.25 % flips
 * between 178 and 179) would send a report at every update, so a new value goes out only once
 * the SoC is this far (in 0.5 % units) from the published one: 0.75 = a quarter step past the
 * next boundary.
 */
constexpr float kPercentReportHysteresis = 0.75f;

/* The voltage sags under the servo and takes about a second to recover: measure no sooner
 * than this after a move.
 */
constexpr uint32_t kMoveSettleMs = 2000;

/* The NTC reading is believed inside this range, °C; outside it (missing or open
 * thermistor), the gauge uses the PMIC's die temperature instead.
 */
constexpr float kNtcMinC = -30.f;
constexpr float kNtcMaxC = 80.f;

/* The nPM1300's IBAT reading isn't accurate under 5 mA, and its step is ~1.09 mA in the 1 A
 * range, so a ~40 uA idle reads as 0 or a full step. On battery, anything below this is replaced
 * by the known idle current; otherwise the gauge overestimates the drain about tenfold.
 */
constexpr float kIbatMinA = 0.005f;
constexpr float kIdleCurrentA = CONFIG_LOCK_BATTERY_IDLE_CURRENT_UA / 1000000.f;

/* nPM PowerUP's bundled LP602760 (1000 mAh) model, the nearest to this 1100 mAh LiPo; not
 * a profile of the cell itself (README.md, "Battery").
 */
const struct battery_model sModel = {
#include "battery_model.inc"
};

const struct device *const sCharger = DEVICE_DT_GET(DT_NODELABEL(pmic_charger));

K_THREAD_STACK_DEFINE(sStack, 3072);
struct k_work_q sQueue;
struct k_work_delayable sUpdateWork;

/* nRF Fuel Gauge state, kept across reboots (updates, resets) in settings. */
uint8_t sStateBuf[1024];

/* Servo time since the last update, and when the last move ended (k_uptime_get_32(), 0 =
 * none yet). Written from the app task, read on the battery queue.
 */
atomic_t sMoveMs;
atomic_t sLastMoveEndMs;

/* Battery queue only. */
int64_t sRefTimeMs;
int64_t sLastSaveMs;
int32_t sChgStatusPrev = -1;
bool sVbusPrev;
bool sNtcValid = true;
bool sMemfaultStarted;

/* Read by Memfault's heartbeat (memfault_platform_get_stateofcharge). */
volatile float sSoc = NAN;
volatile bool sDischarging = true;

struct Reading {
	float voltage;
	/* nrf_fuel_gauge convention: positive = discharging. */
	float current;
	float temp;
	int32_t chgStatus;
	bool vbus;
};

float ReadTemp()
{
	struct sensor_value val;

	if (sNtcValid && sensor_channel_get(sCharger, SENSOR_CHAN_GAUGE_TEMP, &val) == 0) {
		const float t = sensor_value_to_float(&val);

		if (t >= kNtcMinC && t <= kNtcMaxC) {
			return t;
		}

		sNtcValid = false;
		LOG_WRN("Battery NTC reads %d C: using the PMIC die temperature", static_cast<int>(t));
	}

	sensor_channel_get(sCharger, SENSOR_CHAN_DIE_TEMP, &val);
	return sensor_value_to_float(&val);
}

int ReadSensors(Reading &r)
{
	struct sensor_value val;
	int ret = sensor_sample_fetch(sCharger);

	if (ret < 0) {
		return ret;
	}

	sensor_channel_get(sCharger, SENSOR_CHAN_GAUGE_VOLTAGE, &val);
	r.voltage = sensor_value_to_float(&val);

	/* Zephyr: negative = discharging; nrf_fuel_gauge: negative = charging. */
	sensor_channel_get(sCharger, SENSOR_CHAN_GAUGE_AVG_CURRENT, &val);
	r.current = -sensor_value_to_float(&val);

	r.temp = ReadTemp();

	sensor_channel_get(sCharger, static_cast<sensor_channel>(SENSOR_CHAN_NPM13XX_CHARGER_STATUS), &val);
	r.chgStatus = val.val1;

	ret = sensor_attr_get(sCharger, static_cast<sensor_channel>(SENSOR_CHAN_NPM13XX_CHARGER_VBUS_STATUS),
			      static_cast<sensor_attribute>(SENSOR_ATTR_NPM13XX_CHARGER_VBUS_PRESENT), &val);
	if (ret < 0) {
		return ret;
	}
	r.vbus = val.val1 != 0;

	return 0;
}

nrf_fuel_gauge_charge_state GaugeChargeState(int32_t chgStatus)
{
	if (chgStatus & kChgStatusComplete) {
		return NRF_FUEL_GAUGE_CHARGE_STATE_COMPLETE;
	}
	if (chgStatus & kChgStatusTrickle) {
		return NRF_FUEL_GAUGE_CHARGE_STATE_TRICKLE;
	}
	if (chgStatus & kChgStatusCc) {
		/* As the sample: the current may be limited (VBUS, temperature). */
		return NRF_FUEL_GAUGE_CHARGE_STATE_CC_LIMITED;
	}
	if (chgStatus & kChgStatusCv) {
		return NRF_FUEL_GAUGE_CHARGE_STATE_CV;
	}
	return NRF_FUEL_GAUGE_CHARGE_STATE_IDLE;
}

PowerSource::BatChargeStateEnum MatterChargeState(int32_t chgStatus)
{
	switch (GaugeChargeState(chgStatus)) {
	case NRF_FUEL_GAUGE_CHARGE_STATE_COMPLETE:
		return PowerSource::BatChargeStateEnum::kIsAtFullCharge;
	case NRF_FUEL_GAUGE_CHARGE_STATE_IDLE:
		return PowerSource::BatChargeStateEnum::kIsNotCharging;
	default:
		return PowerSource::BatChargeStateEnum::kIsCharging;
	}
}

int InformChargeState(int32_t chgStatus)
{
	union nrf_fuel_gauge_ext_state_info_data info;

	info.charge_state = GaugeChargeState(chgStatus);
	return nrf_fuel_gauge_ext_state_update(NRF_FUEL_GAUGE_EXT_STATE_INFO_CHARGE_STATE_CHANGE, &info);
}

void SaveState()
{
	int ret = nrf_fuel_gauge_state_get(sStateBuf, sizeof(sStateBuf));

	if (ret == 0) {
		ret = settings_save_one(kStateKey, sStateBuf, nrf_fuel_gauge_state_size);
	}
	if (ret < 0) {
		LOG_ERR("Fuel gauge state not saved: %d", ret);
	}
}

/* Runs on the Matter thread. Only changed values are written, see kVoltageReportStepMv and
 * kPercentReportHysteresis. soc2x is the SoC in 0.5 % units, 0 to 200.
 */
void Publish(float soc2x, uint32_t mv, PowerSource::BatChargeLevelEnum level,
	     PowerSource::BatChargeStateEnum chgState)
{
	using namespace PowerSource::Attributes;

	static bool sPublished;
	static uint8_t sPercent2x;
	static uint32_t sMv;
	static PowerSource::BatChargeLevelEnum sLevel;
	static PowerSource::BatChargeStateEnum sChgState;

	const long rounded = lroundf(soc2x);
	/* 0 and 100 % go out at once: the hysteresis would otherwise leave a full battery at 99.5 %. */
	const bool atEnd = (rounded == 0 || rounded == 200) && rounded != sPercent2x;

	if (!sPublished || atEnd || fabsf(soc2x - sPercent2x) >= kPercentReportHysteresis) {
		sPercent2x = static_cast<uint8_t>(rounded);
		BatPercentRemaining::Set(kPowerSourceEndpointId, sPercent2x);
	}
	if (!sPublished || (mv > sMv ? mv - sMv : sMv - mv) >= kVoltageReportStepMv) {
		BatVoltage::Set(kPowerSourceEndpointId, mv);
		sMv = mv;
	}
	if (!sPublished || level != sLevel) {
		BatChargeLevel::Set(kPowerSourceEndpointId, level);
		sLevel = level;
	}
	if (!sPublished || chgState != sChgState) {
		BatChargeState::Set(kPowerSourceEndpointId, chgState);
		sChgState = chgState;
	}
	sPublished = true;
}

void Reschedule(bool vbus)
{
	k_work_reschedule_for_queue(&sQueue, &sUpdateWork,
				    K_SECONDS(vbus ? CONFIG_LOCK_BATTERY_CHARGING_UPDATE_INTERVAL_S :
						     CONFIG_LOCK_BATTERY_UPDATE_INTERVAL_S));
}

void Update(struct k_work *)
{
	const uint32_t lastMoveEnd = atomic_get(&sLastMoveEndMs);

	if (lock_moving() || (lastMoveEnd != 0 && k_uptime_get_32() - lastMoveEnd < kMoveSettleMs)) {
		k_work_reschedule_for_queue(&sQueue, &sUpdateWork, K_MSEC(kMoveSettleMs));
		return;
	}

	Reading r;
	int ret = ReadSensors(r);

	if (ret < 0) {
		LOG_ERR("nPM1300 read failed: %d", ret);
		Reschedule(sVbusPrev);
		return;
	}

	if (r.vbus != sVbusPrev) {
		nrf_fuel_gauge_ext_state_update(r.vbus ? NRF_FUEL_GAUGE_EXT_STATE_INFO_VBUS_CONNECTED :
							 NRF_FUEL_GAUGE_EXT_STATE_INFO_VBUS_DISCONNECTED,
						nullptr);
		LOG_INF("USB power %s", r.vbus ? "connected" : "removed");
		sVbusPrev = r.vbus;
	}

	const bool chgChanged = r.chgStatus != sChgStatusPrev;

	if (chgChanged) {
		InformChargeState(r.chgStatus);
		sChgStatusPrev = r.chgStatus;
	}

	const int64_t now = k_uptime_get();
	const float dt = static_cast<float>(now - sRefTimeMs) / 1000.f;

	sRefTimeMs = now;

	/* Add the servo moves' charge, which the PMIC didn't see, as an average over the
	 * interval.
	 */
	const uint32_t moveMs = static_cast<uint32_t>(atomic_clear(&sMoveMs));
	float current = (!r.vbus && fabsf(r.current) < kIbatMinA) ? kIdleCurrentA : r.current;

	if (moveMs != 0 && dt > 0.f) {
		current += (CONFIG_LOCK_BATTERY_MOVE_CURRENT_MA / 1000.f) * (moveMs / 1000.f) / dt;
	}

	float soc;
	struct nrf_fuel_gauge_state_info info;

	ret = nrf_fuel_gauge_process(r.voltage, current, r.temp, dt, &soc, &info);
	if (ret < 0 || !std::isfinite(soc)) {
		LOG_ERR("Fuel gauge process failed: %d", ret);
		Reschedule(r.vbus);
		return;
	}

	/* The lock sleeps until the next update: tell the gauge what that costs. */
	if (!r.vbus) {
		ret = nrf_fuel_gauge_idle_set(r.voltage, r.temp, kIdleCurrentA);
		if (ret < 0) {
			LOG_ERR("Fuel gauge idle set failed: %d", ret);
		}
	}

	const auto chgState = MatterChargeState(r.chgStatus);
	const bool discharging = chgState != PowerSource::BatChargeStateEnum::kIsCharging;
	const uint32_t mv = static_cast<uint32_t>(lroundf(r.voltage * 1000.f));

	if (sDischarging && !discharging) {
		memfault_metrics_battery_stopped_discharging();
	}
	sSoc = soc;
	sDischarging = discharging;
	if (!sMemfaultStarted) {
		memfault_metrics_battery_boot();
		sMemfaultStarted = true;
	}
	MEMFAULT_METRIC_SET_UNSIGNED(battery_mv, mv);

	LOG_INF("Battery %u mV, %d mA, %d C, SoC %d.%d %%, move %u ms", mv,
		static_cast<int>(lroundf(current * 1000.f)), static_cast<int>(lroundf(r.temp)),
		static_cast<int>(soc), static_cast<int>(soc * 10.f) % 10, moveMs);

	const float soc2x = CLAMP(soc * 2.f, 0.f, 200.f);
	const auto level = soc < kCriticalSoc ? PowerSource::BatChargeLevelEnum::kCritical :
			   soc < kWarningSoc  ? PowerSource::BatChargeLevelEnum::kWarning :
						PowerSource::BatChargeLevelEnum::kOk;

	CHIP_ERROR err = SystemLayer().ScheduleLambda(
		[soc2x, mv, level, chgState] { Publish(soc2x, mv, level, chgState); });

	if (err != CHIP_NO_ERROR) {
		LOG_ERR("Failed to schedule the battery report: %" CHIP_ERROR_FORMAT, err.Format());
	}

	if ((chgChanged && chgState == PowerSource::BatChargeStateEnum::kIsAtFullCharge) ||
	    now - sLastSaveMs >= CONFIG_LOCK_BATTERY_STATE_SAVE_INTERVAL_MIN * 60 * 1000LL) {
		SaveState();
		sLastSaveMs = now;
	}

	Reschedule(r.vbus);
}
} /* namespace */

extern "C" int memfault_platform_get_stateofcharge(sMfltPlatformBatterySoc *soc)
{
	const float value = sSoc;

	soc->discharging = sDischarging;
	if (std::isnan(value)) {
		return -1;
	}
	soc->soc = static_cast<uint32_t>(lroundf(value * CONFIG_MEMFAULT_METRICS_BATTERY_SOC_PCT_SCALE_VALUE));
	return 0;
}

namespace Battery {

int Init()
{
	if (!device_is_ready(sCharger)) {
		LOG_ERR("nPM1300 charger not ready");
		return -ENODEV;
	}

	Reading r;
	int ret = ReadSensors(r);

	if (ret < 0) {
		LOG_ERR("nPM1300 read failed: %d", ret);
		return ret;
	}

	struct nrf_fuel_gauge_init_parameters params = {};

	params.v0 = r.voltage;
	params.i0 = r.current;
	params.t0 = r.temp;
	params.model = &sModel;

	/* Resume from the saved state (an update or a reset keeps the gauge's history). */
	const ssize_t len = settings_load_one(kStateKey, sStateBuf, sizeof(sStateBuf));

	if (len == static_cast<ssize_t>(nrf_fuel_gauge_state_size) &&
	    nrf_fuel_gauge_state_compatible_check(sStateBuf, len) == 0) {
		params.state = sStateBuf;
		params.state_size = len;
	}

	ret = nrf_fuel_gauge_init(&params, nullptr);
	if (ret < 0 && params.state != nullptr) {
		LOG_WRN("Saved fuel gauge state refused (%d), starting fresh", ret);
		params.state = nullptr;
		ret = nrf_fuel_gauge_init(&params, nullptr);
	}
	if (ret < 0) {
		LOG_ERR("Fuel gauge init failed: %d", ret);
		return ret;
	}
	LOG_INF("Fuel gauge %s, %s, %u mV", nrf_fuel_gauge_version,
		params.state != nullptr ? "saved state" : "fresh start",
		static_cast<unsigned>(lroundf(r.voltage * 1000.f)));

	struct sensor_value val;

	sensor_channel_get(sCharger, SENSOR_CHAN_GAUGE_DESIRED_CHARGING_CURRENT, &val);

	const float chargeCurrent = sensor_value_to_float(&val);
	union nrf_fuel_gauge_ext_state_info_data info;

	info.charge_current_limit = chargeCurrent;
	nrf_fuel_gauge_ext_state_update(NRF_FUEL_GAUGE_EXT_STATE_INFO_CHARGE_CURRENT_LIMIT, &info);
	/* The nPM1300 terminates at 10 % of the charge current by default. */
	info.charge_term_current = chargeCurrent / 10.f;
	nrf_fuel_gauge_ext_state_update(NRF_FUEL_GAUGE_EXT_STATE_INFO_TERM_CURRENT, &info);
	nrf_fuel_gauge_ext_state_update(r.vbus ? NRF_FUEL_GAUGE_EXT_STATE_INFO_VBUS_CONNECTED :
						 NRF_FUEL_GAUGE_EXT_STATE_INFO_VBUS_DISCONNECTED,
					nullptr);
	InformChargeState(r.chgStatus);
	sChgStatusPrev = r.chgStatus;
	sVbusPrev = r.vbus;

	sRefTimeMs = k_uptime_get();
	sLastSaveMs = sRefTimeMs;

	/* The battery powers the whole node. */
	SystemLayer().ScheduleLambda([] {
		EndpointId endpoints[] = { 0, kPowerSourceEndpointId };
		CHIP_ERROR err = PowerSourceServer::Instance().SetEndpointList(kPowerSourceEndpointId,
										  Span<EndpointId>(endpoints));

		if (err != CHIP_NO_ERROR) {
			LOG_ERR("Power Source endpoint list not set: %" CHIP_ERROR_FORMAT, err.Format());
		}
	});

	/* A queue of its own: a measurement sleeps ~1 ms for the ADC, and the system workqueue
	 * runs lock.c's reed and move handling.
	 */
	k_work_queue_init(&sQueue);
	k_work_queue_start(&sQueue, sStack, K_THREAD_STACK_SIZEOF(sStack), K_LOWEST_APPLICATION_THREAD_PRIO,
			   nullptr);
	k_thread_name_set(&sQueue.thread, "battery");
	k_work_init_delayable(&sUpdateWork, Update);
	k_work_reschedule_for_queue(&sQueue, &sUpdateWork, K_SECONDS(1));

	return 0;
}

void NoteMove(uint32_t ms)
{
	atomic_add(&sMoveMs, static_cast<atomic_val_t>(ms));
	/* | 1: 0 means no move yet. */
	atomic_set(&sLastMoveEndMs, static_cast<atomic_val_t>(k_uptime_get_32() | 1));
}

} /* namespace Battery */
