/*
 * SMP is open (no pairing), so anyone in BLE range could send "os reset" and reboot the lock at
 * will: offline in Home for a while, a LockOperation event per boot, a reboot mid-move leaves the
 * bolt NotFullyLocked, and the BLE fallback's pairing lockout restarts its timer. A reset is only
 * accepted while MCUboot has an image waiting in slot 1 (marked for test or confirmed), which is
 * where every DFU stands just before its reset. Not authentication: someone could upload and mark
 * a small image first, but each reboot then costs them an upload, and MCUboot discards the image.
 */

#include "smp_reset_guard.h"

#include <zephyr/dfu/mcuboot.h>
#include <zephyr/logging/log.h>
/* callbacks.h first: the group headers use its event macros. */
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>
#include <zephyr/mgmt/mcumgr/grp/os_mgmt/os_mgmt_callbacks.h>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

namespace {
enum mgmt_cb_return OnReset(uint32_t /* event */, enum mgmt_cb_return /* prev_status */, int32_t *rc,
			    uint16_t * /* group */, bool * /* abort_more */, void * /* data */,
			    size_t /* data_size */)
{
	const int swapType = mcuboot_swap_type();

	if (swapType == BOOT_SWAP_TYPE_TEST || swapType == BOOT_SWAP_TYPE_PERM) {
		return MGMT_CB_OK;
	}

	LOG_WRN("SMP reset refused: no update pending (%d)", swapType);
	*rc = MGMT_ERR_EACCESSDENIED;
	return MGMT_CB_ERROR_RC;
}

mgmt_callback sResetCallback = {
	.callback = OnReset,
	.event_id = MGMT_EVT_OP_OS_MGMT_RESET,
};
} /* namespace */

namespace SmpResetGuard {

void Init()
{
	mgmt_callback_register(&sResetCallback);
}

} /* namespace SmpResetGuard */
