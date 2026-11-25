/*
 * Lock and unlock over BLE when Home can't reach the lock (power cut, hub off): see
 * ble_fallback.cpp.
 */

#pragma once

#include <cstdint>

namespace BleFallback {

/* After Nrf::Matter::StartServer (reads the Thread network data). advertisingPriority is the
 * NUS request's place in the Matter BLE advertising arbiter.
 */
int Init(uint8_t advertisingPriority);

/* Sends a lock state line to a connected phone while the fallback is on; no-op otherwise. */
void Notify(const char *text);

} /* namespace BleFallback */
