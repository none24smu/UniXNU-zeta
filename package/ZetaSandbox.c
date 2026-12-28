/*
 * Surface Duo 2 (zeta): Apple's iOS sandbox profiles in the macOS 26.5 Sandbox extension.
 *
 * iOS puts most services into a sandbox profile: named by the entitlement com.apple.private.sandbox.profile:embedded, or by the
 * program itself (sandbox_init). The macOS extension reads the same format but only carries 14 profiles, none of them iOS's, so
 * wifip2pd ("am I in a sandbox?") and nesessionmanager ("profile not found") stop. ios/sandbox.py takes the profiles out of the iOS
 * kernel of the IPSW, puts their operations in the order of the macOS extension, and the build hands them over in /chosen.
 * scripts/patch-sandbox.py connects the hook_ functions below to the extension and fills in the addresses of its own functions.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <pexpert/device_tree.h>
#include <sys/proc.h>

/* The extension's functions, in the order of patch-sandbox.py's list */
struct sandbox_functions {
	int (*collection_init)(void *collection, const char *what, const void *data, size_t size, void (*add)(void *));
	void (*builtin_register)(void *profile);
	void *(*builtin_lookup)(const char *name);
	void (*profile_release)(void *profile);
	void *(*entitlement)(void *cred, const char *key);
	const char *(*string)(void *object, size_t *length);
};
__attribute__((used, section("__DATA,__data"))) volatile uintptr_t zeta_sandbox_functions[6] = {1, 1, 1, 1, 1, 1};
#define EXTENSION ((const struct sandbox_functions *)(uintptr_t)zeta_sandbox_functions)

#define PROFILE_NAME(p)         (*(const char *const *)((const char *)(p) + 0xa8))
#define PROFILE_COLLECTION(p)   (*(const void *const *)((const char *)(p) + 0xb0))

extern void zeta_object_release(const void *) __asm__("__ZNK8OSObject7releaseEv");

int hook_collection_init(void *, const char *, const void *, size_t, void (*)(void *));
void *hook_builtin_lookup(const char *);
void *hook_entitlement(void *, const char *);
bool zeta_sandbox_profile(const char *);

static uint64_t ios_profiles[0xb8 / 8];
static unsigned registered;

/* The profiles in use. The others are being tried one after the other ("profile NAME" in the kernel shell turns one round): with
 * containermanagerd and com.apple.driverkitd in theirs iOS does not get to the Home Screen, and WirelessRadioManagerd stops. */
#define TURNED_PROFILES 64
static const char *const used[] = {
	"wifip2pd", "com.apple.nesessionmanager", "fileprovider-resolver-service",
	"blastdoor-messages", "blastdoor-ids", "blastdoor-thumbnails", "blastdoor-airlock",
};
static char turned[TURNED_PROFILES][48];
static unsigned turned_count;

static bool
in_use(const char *name)
{
	bool use = false;

	for (unsigned i = 0; i < sizeof(used) / sizeof(used[0]); i++) {
		use = use || !strcmp(name, used[i]);
	}
	for (unsigned i = 0; i < turned_count; i++) {
		use ^= !strcmp(name, turned[i]);
	}
	return use;
}

static void
add(void *profile)
{
	void *there = EXTENSION->builtin_lookup(PROFILE_NAME(profile));

	if (there) {                    /* macOS has one of that name: a second one is a panic */
		EXTENSION->profile_release(there);
		return;
	}
	EXTENSION->builtin_register(profile);
	registered++;
}

/* Loaded with macOS's own list, while the policy starts: a program's start, where they are needed, has too little kernel stack left. */
int
hook_collection_init(void *collection, const char *what, const void *data, size_t size, void (*each)(void *))
{
	int error = EXTENSION->collection_init(collection, what, data, size, each);
	const void *ios;
	unsigned int length;
	DTEntry chosen;
	void *copy;

	if (error || SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "sandbox-profiles-ios27", &ios, &length) != kSuccess || length < 1024 ||
	    (copy = IOMallocData(length)) == NULL) {
		return error;
	}
	memcpy(copy, ios, length);
	error = EXTENSION->collection_init(ios_profiles, "iOS builtin collection", copy, length, add);
	printf("sandbox: %u iOS profiles, error %d\n", registered, error);
	return 0;
}

/* A profile by name, for a program that asks for one: iOS's only if it is in use */
void *
hook_builtin_lookup(const char *name)
{
	void *profile = EXTENSION->builtin_lookup(name);

	if (profile && PROFILE_COLLECTION(profile) == ios_profiles && !in_use(name)) {
		EXTENSION->profile_release(profile);
		return NULL;
	}
	return profile;
}

void *
hook_entitlement(void *cred, const char *key)
{
	void *value = EXTENSION->entitlement(cred, key);
	const char *name;
	size_t length = 0;

	if (value || (value = EXTENSION->entitlement(cred, "com.apple.private.sandbox.profile:embedded")) == NULL) {
		return value;
	}
	if ((name = EXTENSION->string(value, &length)) != NULL && length && in_use(name)) {
		return value;
	}
	zeta_object_release(value);
	return NULL;
}

/* iOS programs get their profile from the kernel, as on iOS, and not from their own library, as iPhone apps on a Mac do.
 * The extension has the profile's name in x21 at the place that asks for the platform. */
__attribute__((used)) static int
platform_of(proc_t p, const char *profile)
{
	return (uintptr_t)profile > 4096 && in_use(profile) ? 10 : (int)proc_platform(p);
}
__asm__(".text\n.globl _hook_platform\n.p2align 2\n_hook_platform:\nmov x1, x21\nb _platform_of\n");

/* the kernel shell's "profile NAME" */
bool
zeta_sandbox_profile(const char *name)
{
	void *profile = EXTENSION->builtin_lookup(name);

	if (!profile) {
		return false;
	}
	EXTENSION->profile_release(profile);
	if (turned_count == TURNED_PROFILES) {
		return false;
	}
	strlcpy(turned[turned_count++], name, sizeof(turned[0]));
	printf("sandbox: profile %s %s use\n", name, in_use(name) ? "in" : "out of");
	return true;
}
