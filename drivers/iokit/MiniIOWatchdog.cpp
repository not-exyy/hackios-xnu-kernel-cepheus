/* A software watchdog for RAM bring-up without a Qualcomm watchdog backend.
 * The deadline is refreshed by watchdogd, never by the kernel itself. A
 * missed heartbeat panics back to HakiOS while the kernel can schedule.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <pexpert/pexpert.h>

#include "MiniDrivers.h"

extern "C" void hakios_tl(const char *format, ...) __printflike(1, 2);

namespace {
constexpr char accessEntitlement[] = "com.apple.private.iowatchdog.user-access";
constexpr uint32_t startupGraceSeconds = 180;
constexpr uint32_t defaultHeartbeatTimeoutSeconds = 45; /* watchdogd checks in about every ten seconds */
constexpr uint32_t maxHeartbeatTimeoutSeconds = 300;
constexpr uint32_t checkEnabled = 0;
constexpr uint32_t checkIn = 1;
constexpr uint32_t requestPanic = 2;
constexpr size_t panicReasonSize = 0x800;
constexpr uint32_t checkUserspaceDefanged = 5;
constexpr uint32_t checkIOKitMonitoringEnabled = 9;

IOLock *watchdogLock;
thread_call_t watchdogCall;
uint64_t watchdogDeadline;
uint32_t heartbeatTimeoutSeconds = defaultHeartbeatTimeoutSeconds;
bool watchdogExpired;
bool firstCheckIn;

bool canReportWatchdog(task_t task)
{
	if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		return false;
	}
	OSObject *entitlement = IOUserClient::copyClientEntitlement(task, accessEntitlement);
	bool entitled = entitlement == kOSBooleanTrue;
	OSSafeReleaseNULL(entitlement);
	return entitled;
}

void armWatchdog(uint32_t seconds)
{
	clock_interval_to_deadline(seconds, kSecondScale, &watchdogDeadline);
	thread_call_enter_delayed(watchdogCall, watchdogDeadline);
}

void expireWatchdog(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(watchdogLock);
	if (mach_absolute_time() < watchdogDeadline) {
		thread_call_enter_delayed(watchdogCall, watchdogDeadline);
		IOLockUnlock(watchdogLock);
		return;
	}
	watchdogExpired = true;
	IOLockUnlock(watchdogLock);
	panic("HakiOS software watchdog: missed watchdogd heartbeat");
}
}

class IOWatchdog : public IOService
{
	OSDeclareDefaultStructors(IOWatchdog);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

class IOWatchdogUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOWatchdogUserClient);
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

/* The watchdog daemon records its boot diagnostics here on platforms with no Apple PMU. */
class HakiOSBootStageRecorder : public IOService
{
	OSDeclareDefaultStructors(HakiOSBootStageRecorder);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOWatchdog, IOService);
OSDefineMetaClassAndStructors(IOWatchdogUserClient, IOUserClient);
OSDefineMetaClassAndStructors(HakiOSBootStageRecorder, IOService);

bool
HakiOSBootStageRecorder::start(IOService *provider)
{
	if (!IOService::start(provider) || !setProperty("IOPMUPrimary", 1, 32)) {
		return false;
	}
	registerService();
	return true;
}

IOReturn
HakiOSBootStageRecorder::setProperties(OSObject *properties)
{
	if (!canReportWatchdog(current_task())) {
		return kIOReturnNotPrivileged;
	}
	OSDictionary *values = OSDynamicCast(OSDictionary, properties);
	if (values == nullptr || values->getCount() != 1) {
		return kIOReturnBadArgument;
	}
	const char *stageKey = "IOPMUBootStage";
	OSNumber *stage = OSDynamicCast(OSNumber, values->getObject(stageKey));
	if (stage != nullptr && stage->unsigned64BitValue() <= UINT8_MAX) {
		if (!setProperty(stageKey, stage)) {
			return kIOReturnNoMemory;
		}
		hakios_tl("HakiOS boot stage: %#x\n", stage->unsigned32BitValue());
		return kIOReturnSuccess;
	}
	const char *appNameKey = "IOPMUBootAppName";
	OSString *appName = OSDynamicCast(OSString, values->getObject(appNameKey));
	if (appName != nullptr && appName->getLength() <= 255) {
		return setProperty(appNameKey, appName) ? kIOReturnSuccess : kIOReturnNoMemory;
	}
	return kIOReturnBadArgument;
}

bool
IOWatchdog::start(IOService *provider)
{
	if (!IOService::start(provider) || !setProperty(kIOUserClientClassKey, "IOWatchdogUserClient")) {
		return false;
	}
	watchdogLock = IOLockAlloc();
	if (watchdogLock == nullptr) {
		return false;
	}
	watchdogCall = thread_call_allocate(expireWatchdog, nullptr);
	if (watchdogCall == nullptr) {
		IOLockFree(watchdogLock);
		watchdogLock = nullptr;
		return false;
	}
	IOLockLock(watchdogLock);
	armWatchdog(startupGraceSeconds);
	IOLockUnlock(watchdogLock);
	registerService();
	return true;
}

bool
IOWatchdogUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	return type == 1 && IOUserClient::initWithTask(owningTask, securityID, type);
}

IOReturn
IOWatchdogUserClient::clientClose()
{
	/* A crash or connection close must not disarm the watchdog. */
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOWatchdogUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *, OSObject *, void *)
{
	if (!canReportWatchdog(current_task())) {
		return kIOReturnNotPrivileged;
	}
	if (args == nullptr || args->scalarInputCount != 0 ||
	    args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
		return kIOReturnBadArgument;
	}
	if (selector == requestPanic) {
		if (args->structureInput == nullptr || args->structureInputSize != panicReasonSize ||
		    args->structureOutputSize != 0 || args->scalarOutputCount != 0) {
			return kIOReturnBadArgument;
		}
		char reason[panicReasonSize + 1];
		memcpy(reason, args->structureInput, panicReasonSize);
		reason[panicReasonSize] = '\0';
		panic("watchdogd: %s", reason);
	}
	if (args->structureInputSize != 0) {
		return kIOReturnBadArgument;
	}
	switch (selector) {
	case checkEnabled:
	case checkUserspaceDefanged:
		if (args->scalarOutputCount != 1 || args->scalarOutput == nullptr || args->structureOutputSize != 0) {
			return kIOReturnBadArgument;
		}
		args->scalarOutput[0] = selector == checkEnabled;
		return kIOReturnSuccess;
	case checkIn: {
		if (args->scalarOutputCount != 0 || args->structureOutputSize != 0) {
			return kIOReturnBadArgument;
		}
		IOLockLock(watchdogLock);
		if (watchdogExpired || mach_absolute_time() >= watchdogDeadline) {
			IOLockUnlock(watchdogLock);
			return kIOReturnNotReady;
		}
		armWatchdog(heartbeatTimeoutSeconds);
		bool report = !firstCheckIn;
		firstCheckIn = true;
		IOLockUnlock(watchdogLock);
		if (report) {
			hakios_tl("HakiOS software watchdog: first watchdogd heartbeat\n");
		}
		return kIOReturnSuccess;
	}
	case checkIOKitMonitoringEnabled:
		if (args->scalarOutputCount != 0 || args->structureOutputSize != 2 || args->structureOutput == nullptr) {
			return kIOReturnBadArgument;
		}
		/* This backend enforces the daemon heartbeat and does not monitor IOKit busy time. */
		memset(args->structureOutput, 0, 2);
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

void
MiniIOWatchdogStart()
{
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("software_watchdog", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	/* A slow emulator can need more time between genuine daemon check-ins. */
	uint32_t requestedTimeout = 0;
	if (PE_parse_boot_argn("software_watchdog_timeout", &requestedTimeout, sizeof(requestedTimeout)) &&
	    requestedTimeout >= defaultHeartbeatTimeoutSeconds && requestedTimeout <= maxHeartbeatTimeoutSeconds) {
		heartbeatTimeoutSeconds = requestedTimeout;
		IOLog("HakiOS software watchdog: heartbeat timeout %u seconds\n", heartbeatTimeoutSeconds);
	}
	IOService *resources = IOService::getResourceService();
	HakiOSBootStageRecorder *recorder = OSTypeAlloc(HakiOSBootStageRecorder);
	if (resources == nullptr || recorder == nullptr || !recorder->init() || !recorder->attach(resources)) {
		OSSafeReleaseNULL(recorder);
		hakios_tl("HakiOS boot stage: could not attach the recorder\n");
		return;
	}
	bool recording = recorder->start(resources);
	if (!recording) {
		recorder->detach(resources);
	}
	recorder->release();
	if (!recording) {
		hakios_tl("HakiOS boot stage: could not start the recorder\n");
		return;
	}

	IOWatchdog *service = OSTypeAlloc(IOWatchdog);
	if (service == nullptr || !service->init() || !service->attach(resources)) {
		OSSafeReleaseNULL(service);
		hakios_tl("HakiOS software watchdog: could not attach the service\n");
		return;
	}
	if (!service->start(resources)) {
		service->detach(resources);
		hakios_tl("HakiOS software watchdog: could not start the service\n");
	}
	service->release();
}
