/*
 * "Buzz + door": the intercom buzzer (nordic-stuff/intercom_buzzer) sends a signed Thread UDP
 * message that unlocks the bolt. Both devices are on the same Thread network, so no hub or
 * controller is in the path.
 */

#pragma once

namespace DoorLink {

/* Needs the Thread stack up (after Nrf::Matter::StartServer). A failure is logged and leaves the
 * lock working without Buzz + door.
 */
int Init();

} /* namespace DoorLink */
