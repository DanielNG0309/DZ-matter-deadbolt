/*
 * Battery state of charge from the XIAO's nPM1300 and nRF Fuel Gauge, reported through the
 * Matter Power Source cluster (lock endpoint) and Memfault.
 */

#pragma once

#include <cstdint>

namespace Battery {

/* Needs the Matter stack and settings initialized (after Nrf::Matter::PrepareServer). A
 * failure is logged and leaves the lock running without battery reports.
 */
int Init();

/* A servo move ran for ms. Its current goes battery -> relay -> servo and bypasses the
 * nPM1300, so the gauge never measures it: this adds it back at the next update.
 */
void NoteMove(uint32_t ms);

} /* namespace Battery */
