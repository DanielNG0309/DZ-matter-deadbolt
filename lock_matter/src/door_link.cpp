/*
 * Message: "BZD1", a big-endian 32-bit counter, then the first 16 bytes of HMAC-SHA256 over those
 * 8 bytes, keyed with CONFIG_DOOR_LINK_KEY. A counter must be higher than the last accepted one,
 * which stays in settings, so a captured message can't be replayed.
 *
 * The buzzer sends it to the Realm-Local All Thread Nodes address, which the parent queues for
 * this sleepy device until its next poll, and sends it twice; the repeat is dropped here by its
 * counter.
 */

#include "door_link.h"

#include "app/task_executor.h"
#include "bolt_lock_manager.h"

#include <crypto/CHIPCryptoPAL.h>
#include <platform/CHIPDeviceLayer.h>

#include <openthread/message.h>
#include <openthread/udp.h>

#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <cerrno>
#include <cstring>

LOG_MODULE_DECLARE(app, CONFIG_CHIP_APP_LOG_LEVEL);

using namespace ::chip;
using namespace ::chip::DeviceLayer;

namespace {
constexpr uint16_t kPort = 49513;
constexpr uint8_t kMagic[4] = { 'B', 'Z', 'D', '1' };
constexpr size_t kKeySize = 32;
constexpr size_t kTagSize = 16;
constexpr char kCounterKey[] = "doorlink/rx";

struct Packet {
	uint8_t mMagic[sizeof(kMagic)];
	uint8_t mCounter[4];
	uint8_t mTag[kTagSize];
} __packed;

BUILD_ASSERT(sizeof(CONFIG_DOOR_LINK_KEY) - 1 == kKeySize * 2, "CONFIG_DOOR_LINK_KEY must be 64 hex digits");

uint8_t sKey[kKeySize];
uint32_t sLastCounter;
otUdpSocket sSocket;

/* App task. Only reached with a valid signature. */
void HandleUnlock(uint32_t counter)
{
	if (counter <= sLastCounter) {
		LOG_INF("Door unlock %u ignored, last %u", counter, sLastCounter);
		return;
	}

	sLastCounter = counter;

	const int ret = settings_save_one(kCounterKey, &counter, sizeof(counter));

	if (ret) {
		LOG_ERR("Door link counter not saved: %d", ret);
	}

	LOG_INF("Door unlock %u", counter);
	BoltLockMgr().Unlock(BoltLockManager::OperationSource::kProprietaryRemote);
}

/* OpenThread thread. */
void Receive(void * /* context */, otMessage *message, const otMessageInfo * /* info */)
{
	Packet packet;
	uint8_t tag[Crypto::kSHA256_Hash_Length];
	Crypto::HMAC_sha hmac;

	VerifyOrReturn(otMessageGetLength(message) - otMessageGetOffset(message) == sizeof(packet));
	VerifyOrReturn(otMessageRead(message, otMessageGetOffset(message), &packet, sizeof(packet)) == sizeof(packet));
	VerifyOrReturn(memcmp(packet.mMagic, kMagic, sizeof(kMagic)) == 0);

	const CHIP_ERROR err = hmac.HMAC_SHA256(sKey, sizeof(sKey), reinterpret_cast<const uint8_t *>(&packet),
						offsetof(Packet, mTag), tag, sizeof(tag));

	if (err != CHIP_NO_ERROR || !Crypto::IsBufferContentEqualConstantTime(packet.mTag, tag, sizeof(packet.mTag))) {
		LOG_WRN("Door unlock with a bad signature");
		return;
	}

	const uint32_t counter = sys_get_be32(packet.mCounter);

	Nrf::PostTask([counter] { HandleUnlock(counter); });
}
} /* namespace */

namespace DoorLink {

int Init()
{
	if (hex2bin(CONFIG_DOOR_LINK_KEY, kKeySize * 2, sKey, sizeof(sKey)) != sizeof(sKey)) {
		LOG_ERR("CONFIG_DOOR_LINK_KEY is not hex");
		return -EINVAL;
	}

	if (settings_load_one(kCounterKey, &sLastCounter, sizeof(sLastCounter)) != sizeof(sLastCounter)) {
		sLastCounter = 0;
	}

	otSockAddr addr{};

	addr.mPort = kPort;

	ThreadStackMgr().LockThreadStack();
	otInstance *instance = ThreadStackMgrImpl().OTInstance();
	otError err = otUdpOpen(instance, &sSocket, Receive, nullptr);
	if (err == OT_ERROR_NONE) {
		err = otUdpBind(instance, &sSocket, &addr, OT_NETIF_THREAD);
	}
	ThreadStackMgr().UnlockThreadStack();

	if (err != OT_ERROR_NONE) {
		LOG_ERR("Door link socket: %d", err);
		return -EIO;
	}

	LOG_INF("Door link ready, last counter %u", sLastCounter);
	return 0;
}

} /* namespace DoorLink */
