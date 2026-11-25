/*
 * Refuses SMP "os reset" unless MCUboot has an update pending (smp_reset_guard.cpp).
 */

#pragma once

namespace SmpResetGuard {

void Init();

} /* namespace SmpResetGuard */
