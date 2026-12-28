// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mutually exclusive offline probes: unchanged target keystore loading, or
// ephemeral notification-only service. Neither supplies keys or unlock state.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>
#include "KeyStoreKeys.inc"
extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);
extern "C" {
volatile uint32_t native_keyevents_stage, native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;
void native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}
// sheng-aks=1: the owned AppleKeyStore answers the state queries (no passcode, nothing locked); counters feed the diagnostic
// page's extension rows (slots 0-1): opens/calls, then selector:count per selector seen ('e' = the last answer was an error).
extern char boot_progress_ext[8][48];
volatile uint32_t native_aks_opens, native_aks_calls;
static volatile uint32_t aks_count[96];
static volatile int32_t aks_rc[96];
bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("sheng-aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}
// sheng-aks-sls=<n> overrides the reported lock state (default 0 = unlocked; 3 = MobileKeyBag's "no passcode").
uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("sheng-aks-sls", &value, sizeof(value)) || value > 7) value = 0;
        cached = (int)value;
    }
    return (uint32_t)cached;
}
static void aks_publish(void) {
    // Slot 0: counters; slot 1: selector:count tokens ('e' = the last answer was an error). Slots 2-3 belong to the Data store.
    char row[48];
    unsigned used = 0;
    row[0] = 0;
    for (unsigned sel = 0; sel < 96; ++sel) {
        if (!aks_count[sel]) continue;
        char token[16];
        int n = snprintf(token, sizeof token, "%u:%u%s ", sel, aks_count[sel], aks_rc[sel] ? "e" : "");
        if (n <= 0 || used + (unsigned)n > 46) break;
        memcpy(row + used, token, (size_t)n + 1);
        used += (unsigned)n;
    }
    char head[48];
    snprintf(head, sizeof head, "AKS opens=%u calls=%u", native_aks_opens, native_aks_calls);
    for (unsigned i = 0; i < 47; ++i) boot_progress_ext[0][i] = head[i] ? head[i] : ' ';
    boot_progress_ext[0][47] = 0;
    unsigned i = 0;
    for (; i < 47 && row[i]; ++i) boot_progress_ext[1][i] = row[i];
    for (; i < 47; ++i) boot_progress_ext[1][i] = ' ';
    boot_progress_ext[1][47] = 0;
}
void native_aks_opened(void) {
    native_aks_opens = native_aks_opens + 1;
    aks_publish();
}
void native_aks_call(uint32_t selector, int32_t result) {
    native_aks_calls = native_aks_calls + 1;
    if (selector < 96) { aks_count[selector] = aks_count[selector] + 1; aks_rc[selector] = result; }
    aks_publish();
}
// Every call UniXNU's key store has no answer for (patches/unixnu/keystore). A refused call is told once.
int32_t native_aks_keys(uint32_t selector, IOExternalMethodArguments *args) {
    static uint64_t told[2];
    static unsigned done[2];
    char name[33];
    int32_t rc = ZETA_AKS_NOT_MINE;
    if (!args->structureOutputDescriptor) {
        uint8_t bytes[ZETA_AKS_ANSWER_MAX];
        size_t length = 0;
        rc = zeta_aks_keys(selector, args->scalarInput, args->scalarInputCount, (const uint8_t *)args->structureInput,
                           args->structureInputSize, args->scalarOutput, &args->scalarOutputCount, bytes, &length);
        if (!rc && length) {
            if (!args->structureOutput || args->structureOutputSize < length) rc = kIOReturnNoSpace;
            else {memcpy(args->structureOutput, bytes, length); args->structureOutputSize = (uint32_t)length;}
        }
        memset_s(bytes, sizeof bytes, 0, sizeof bytes);
    }
    if (rc == ZETA_AKS_NOT_MINE) rc = kIOReturnUnsupported;
    const bool key = selector == 10 || selector == 11;
    if (key && !rc && done[selector - 10]++ < 3) {
        proc_selfname(name, sizeof name);
        printf("aks: %s[%d] %s a key of class %u\n", name, proc_selfpid(), selector == 10 ? "wraps" : "unwraps",
               args->scalarInputCount > 1 ? (unsigned)args->scalarInput[1] : 0);
    } else if (rc && selector < 128 && !(told[selector / 64] >> selector % 64 & 1)) {
        told[selector / 64] |= 1ull << selector % 64;
        proc_selfname(name, sizeof name);
        printf("aks: %s[%d] call %u refused %#x (in %u + %u, out %u + %u)\n", name, proc_selfpid(), selector, rc,
               args->scalarInputCount, args->structureInputSize, args->scalarOutputCount, args->structureOutputSize);
    }
    return rc;
}
static void native_keyevents_probe(void) {
    // On by default with sheng-aks=1 (liveactivitiesd traps on a NULL MKBEventsRegister without it);
    // offline-key-events=0 turns it off.
    unsigned enabled = 1, original = 0;
    PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled));
    if (enabled != 1 || native_keyevents_stage) return;
    native_keyevents_stage = 1;
    PE_parse_boot_argn("offline-keystore", &original, sizeof(original));
    native_keyevents_status = kIOReturnNotPermitted;
    // An explicit plane requires a path without a second plane prefix.
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) { native_keyevents_status = kIOReturnNoDevice; return; }
    OSData *data = chosen ? OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage")) : nullptr;
    uint32_t ephemeral = 0;
    if (data && data->getLength() == sizeof(ephemeral))
        memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
    OSSafeReleaseNULL(chosen);
    // A persistent Data store (no ephemeral-storage) still has no SEP: sheng-aks keeps the owned service for it.
    if ((ephemeral != 1 && !native_aks_state_enabled()) || original) return;
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) return;
    IOService *provider = IOService::getResourceService();
    if (!provider) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) return;
    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool initialized = service && service->init();
    bool attached = initialized && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) service->detach(provider);
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        return;
    }
    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
}
volatile uint32_t native_keystore_stage;
volatile int native_keystore_load_status = -1;
volatile uint64_t native_keystore_service;
volatile uint32_t native_keystore_class_size;
__attribute__((noinline)) void native_keystore_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
}
void native_keystore_probe(void) {
    native_keyevents_probe();
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-keystore", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keystore_stage) return;
    native_keystore_stage = 1;
    native_keystore_load_status = OSKext::loadKextWithIdentifier(
        "com.apple.driver.AppleSEPKeyStore", true, false,
        kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    native_keystore_stage = 2;
    if (!native_keystore_load_status) {
        OSDictionary *matching = IOService::serviceMatching("AppleKeyStore");
        IOService *service = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
        native_keystore_service = (uintptr_t)service;
        if (service) native_keystore_class_size = service->getMetaClass()->getClassSize();
        OSSafeReleaseNULL(service);
        OSSafeReleaseNULL(matching);
    }
    native_keystore_stage = 3;
    native_keystore_checkpoint();
}
}
