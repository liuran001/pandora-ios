/*
 * MiniFairPlayIOKit: opt-in software FairPlay IPC bridge for a machine without SEP.
 * Ideas and wire-shape facts from OneiOS kernel/patches/oneios-hosted/fairplay/OneiOSFairPlay.cpp.
 *
 * Boot-arg sw_fairplay_iokit=1 (default 0: off) registers FairPlayIOKit,
 * com_apple_driver_FairPlayIOKit and AvpFairPlayDriver. Selectors 0-5 complete the open/init
 * handshake; 22 returns a software status word, 23 an OHW1 software-information record and 26
 * a software device type. No content keys, Apple-issued identity, playback licence or DRM crypto:
 * every other operation fails with 0xe00002c7, never kIOReturnUnsupported (whose reconnect semantics
 * can loop a client forever). This is an IPC liveness bridge, not a security boundary or FairPlay.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/systm.h>

#include "MiniDrivers.h"

static TUNABLE(bool, gMiniFairPlayEnabled, "sw_fairplay_iokit", false);
static uint64_t gMiniFairPlayLogged[4];
static const IOReturn kMiniFairPlayNotAnswered = (IOReturn)0xe00002c7;

class FairPlayIOKit : public IOService
{
	OSDeclareDefaultStructors(FairPlayIOKit);
public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(FairPlayIOKit, IOService);

bool
FairPlayIOKit::start(IOService * provider)
{
	if (!IOService::start(provider)) return false;
	setProperty(kIOUserClientClassKey, "FairPlayIOKitUserClient");
	registerService();
	return true;
}

class FairPlayIOKitUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(FairPlayIOKitUserClient);
	static IOReturn answer(IOExternalMethodArguments * args, const void * bytes, size_t length);
	static void noteUnanswered(uint32_t selector, IOExternalMethodArguments * args);
public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(FairPlayIOKitUserClient, IOUserClient);

IOReturn
FairPlayIOKitUserClient::clientClose(void)
{
	if (!isInactive()) terminate();
	return kIOReturnSuccess;
}

IOReturn
FairPlayIOKitUserClient::answer(IOExternalMethodArguments * args, const void * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		if (out->getLength() < length) return kIOReturnNoSpace;
		IOReturn rc = out->prepare();
		if (rc == kIOReturnSuccess) {
			out->writeBytes(0, bytes, length);
			out->complete();
			args->structureOutputDescriptorSize = (uint32_t)length;
		}
		return rc;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) return kIOReturnNoSpace;
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t)length;
	return kIOReturnSuccess;
}

void
FairPlayIOKitUserClient::noteUnanswered(uint32_t selector, IOExternalMethodArguments * args)
{
	if (selector < 256) {
		uint64_t bit = 1ULL << (selector % 64);
		if ((__atomic_fetch_or(&gMiniFairPlayLogged[selector / 64], bit, __ATOMIC_RELAXED) & bit) != 0) return;
	}
	char who[32] = "?";
	proc_selfname(who, sizeof(who));
	IOLog("sw_fairplay: %s[%d] selector %u not answered (in=%u out=%u)\n",
	    who, proc_selfpid(), selector, args->structureInputSize, args->structureOutputSize);
}

IOReturn
FairPlayIOKitUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	(void)dispatch; (void)target; (void)reference;
	if (selector <= 5) return kIOReturnSuccess;

	if (selector == 22) {
		const uint32_t software_version = 1;
		return answer(args, &software_version, sizeof(software_version));
	}
	if (selector == 23) {
		uint32_t kind = 1;
		if (args->structureInputSize >= sizeof(kind) && args->structureInput != NULL) {
			memcpy(&kind, args->structureInput, sizeof(kind));
		}
		if (kind == 0 || kind > 3) return kIOReturnBadArgument;
		if (args->structureOutputSize == sizeof(uint32_t)) {
			const uint32_t software_version = 1;
			return answer(args, &software_version, sizeof(software_version));
		}
		struct {
			uint32_t magic;
			uint32_t kind;
			uint64_t value;
			uint32_t flags;
			uint32_t reserved;
		} info = { 0x3148574f, kind, 1, 1, 0 }; /* "OHW1", software bridge present */
		if (kind == 3) info.value = 0x7; /* open/init, software status, device type */
		return answer(args, &info, sizeof(info));
	}
	if (selector == 26) {
		uint8_t type[16] = { 1, 0, 0, 0, 'H', 'a', 'k', 'i', 'O', 'S', 0, 0, 0, 0, 0, 0 };
		if (args->structureOutputSize == sizeof(uint32_t)) return answer(args, type, sizeof(uint32_t));
		return answer(args, type, sizeof(type));
	}

	noteUnanswered(selector, args);
	return kMiniFairPlayNotAnswered;
}

static void
startFairPlayService(IOService * resources, const char * name)
{
	FairPlayIOKit * service = OSTypeAlloc(FairPlayIOKit);
	if (service == NULL) return;
	/* IORegistryEntry::setName() dereferences tables allocated by init(). */
	if (!service->init()) {
		service->release();
		return;
	}
	service->setName(name);
	if (!service->attach(resources)) {
		service->release();
		return;
	}
	if (!service->start(resources)) service->detach(resources);
	service->release();
}

void
MiniFairPlayIOKitStart(void)
{
	if (!gMiniFairPlayEnabled) return;
	IOService * resources = IOService::getResourceService();
	if (resources == NULL) {
		IOLog("sw_fairplay: no IOResources service\n");
		return;
	}
	startFairPlayService(resources, "FairPlayIOKit");
	startFairPlayService(resources, "com_apple_driver_FairPlayIOKit");
	startFairPlayService(resources, "AvpFairPlayDriver");
	IOLog("sw_fairplay: software IPC services ready (no DRM keys or Apple identity)\n");
}
