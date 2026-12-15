/* Read-only AMFI trust-cache query for the original 24B156 launchd job cache. */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>

#include "LaunchdCacheSignature.h"
#include "MiniDrivers.h"

extern "C" void hakios_tl(const char *format, ...) __printflike(1, 2);

namespace {
constexpr char cachePath[] = "/System/Library/xpc/launchd.plist";
constexpr char signaturePath[] = "/System/Library/xpc/launchd.plist.sig";
constexpr char queryEntitlement[] = "com.apple.private.amfi.can-check-trust-cache";
constexpr uint32_t querySelector = 6;
constexpr uint64_t queryStaticTrustCache = 1;

bool readFile(vnode_t file, vfs_context_t ctx, size_t offset, uint8_t *data, size_t length)
{
	int residual = 0;
	return vn_rdwr(UIO_READ, file, reinterpret_cast<char *>(data), static_cast<int>(length), offset,
	           UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &residual, vfs_context_proc(ctx)) == 0 && residual == 0;
}

bool isRootFile(vnode_t file, vfs_context_t ctx, size_t expectedSize)
{
	if (!vnode_isreg(file) || !vnode_vfsisrdonly(file) || !(vfs_flags(vnode_mount(file)) & MNT_ROOTFS)) {
		return false;
	}
	struct vnode_attr attrs;
	VATTR_INIT(&attrs);
	VATTR_WANTED(&attrs, va_data_size);
	return vnode_getattr(file, &attrs, ctx) == 0 && VATTR_IS_SUPPORTED(&attrs, va_data_size) &&
	       attrs.va_data_size == expectedSize;
}

void hashSHA256(const void *data, size_t length, uint8_t *digest)
{
	SHA256_CTX ctx;
	SHA256_Init(&ctx);
	SHA256_Update(&ctx, data, length);
	SHA256_Final(digest, &ctx);
}

bool verifyCacheFiles()
{
	using namespace launchd_cache;
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t cache, signature;
	constexpr int flags = VNODE_LOOKUP_NOFOLLOW_ANY;
	constexpr size_t bufferSize = signatureSize + pageSize;
	bool valid = false;

	if (vnode_open(cachePath, FREAD, 0, flags, &cache, ctx) != 0) {
		return false;
	}
	if (vnode_open(signaturePath, FREAD, 0, flags, &signature, ctx) == 0) {
		if (vnode_mount(cache) == vnode_mount(signature) && isRootFile(cache, ctx, cacheSize) &&
		    isRootFile(signature, ctx, signatureSize)) {
			uint8_t *buffer = static_cast<uint8_t *>(IOMallocData(bufferSize));
			if (buffer != nullptr) {
				valid = readFile(signature, ctx, 0, buffer, signatureSize) &&
				    verify(buffer, signatureSize, cacheSize, buffer + signatureSize,
				    [cache, ctx](size_t offset, uint8_t *data, size_t length) {
					return readFile(cache, ctx, offset, data, length);
				    }, hashSHA256);
				IOFreeData(buffer, bufferSize);
			}
		}
		vnode_close(signature, FREAD, ctx);
	}
	vnode_close(cache, FREAD, ctx);
	return valid;
}
}

class AppleMobileFileIntegrity : public IOService
{
	OSDeclareDefaultStructors(AppleMobileFileIntegrity);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

class AppleMobileFileIntegrityUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleMobileFileIntegrityUserClient);
public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMobileFileIntegrity, IOService);
OSDefineMetaClassAndStructors(AppleMobileFileIntegrityUserClient, IOUserClient);

bool
AppleMobileFileIntegrity::start(IOService *provider)
{
	if (!IOService::start(provider) || !setProperty(kIOUserClientClassKey, "AppleMobileFileIntegrityUserClient")) {
		return false;
	}
	registerService();
	return true;
}

IOReturn
AppleMobileFileIntegrityUserClient::clientClose()
{
	terminate();
	return kIOReturnSuccess;
}

bool
AppleMobileFileIntegrityUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	return type == 0 && IOUserClient::initWithTask(owningTask, securityID, type);
}

IOReturn
AppleMobileFileIntegrityUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *, OSObject *, void *)
{
	using namespace launchd_cache;
	if (selector != querySelector) {
		return kIOReturnUnsupported;
	}
	task_t task = current_task();
	if (clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		return kIOReturnNotPrivileged;
	}
	OSObject *entitlement = copyClientEntitlement(task, queryEntitlement);
	bool entitled = entitlement == kOSBooleanTrue;
	OSSafeReleaseNULL(entitlement);
	if (!entitled) {
		return kIOReturnNotPrivileged;
	}
	if (args == nullptr || args->scalarInputCount != 1 || args->scalarInput == nullptr ||
	    args->scalarInput[0] != queryStaticTrustCache || args->scalarOutputCount != 0 ||
	    args->structureInputSize != cdhashSize || args->structureInput == nullptr ||
	    args->structureInputDescriptor != nullptr || args->structureOutputSize != 0 ||
	    args->structureOutputDescriptor != nullptr) {
		return kIOReturnBadArgument;
	}
	if (memcmp(args->structureInput, trustedDirectory, cdhashSize) != 0 || !verifyCacheFiles()) {
		hakios_tl("AMFI launchd cache: rejected the 24B156 trust query\n");
		return kIOReturnNotFound;
	}
	hakios_tl("AMFI launchd cache: verified the 24B156 signature and all cache pages\n");
	return kIOReturnSuccess;
}

void
MiniAMFICacheStart()
{
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("verify_launchd_cache", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	IOService *resources = IOService::getResourceService();
	AppleMobileFileIntegrity *service = OSTypeAlloc(AppleMobileFileIntegrity);
	if (resources == nullptr || service == nullptr || !service->init() || !service->attach(resources)) {
		OSSafeReleaseNULL(service);
		return;
	}
	if (!service->start(resources)) {
		service->detach(resources);
	}
	service->release();
}
