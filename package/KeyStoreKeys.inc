// The key store calls the keychain needs, after HackiOS drivers/iokit/MiniAppleKeyStore.cpp (a stand-in for Apple's AppleKeyStore).
// securityd gives every keychain item a key of its own and has it wrapped by the key of the item's protection class (selector 10)
// before it stores it, and unwrapped (11) to read it. Without an answer nothing can be stored: bluetoothd quits at its first start
// ("Bluetooth error - restarting, reason=130": its identity root cannot be saved) and Wi-Fi passwords are lost.
// NOT ENCRYPTION. This phone has no Secure Enclave driver, so there is no secret to wrap with: the wrapping is a reversible
// transformation. Whoever can read the phone's storage can read the keychain.
#define ZETA_AKS_NOT_MINE   1               /* this call is not answered here */
#define ZETA_AKS_ANSWER_MAX 72
#define ZETA_AKS_BAD        ((int)0xe00002c2)   /* kIOReturnBadArgument */
#define ZETA_AKS_DENIED     ((int)0xe00002e2)   /* kIOReturnNotPermitted */
#define ZETA_AKS_PASSCODE_ONLY 12           /* kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly: there is no passcode */

static void zeta_aks_mix(uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; i++) bytes[i] ^= (uint8_t)(0x5a + 37 * i);
}

// bytes: ZETA_AKS_ANSWER_MAX long, the caller hands *length of it out and clears it.
static int zeta_aks_keys(uint32_t selector, const uint64_t *in, uint32_t in_count, const uint8_t *data, size_t size,
                         uint64_t *out, uint32_t *out_count, uint8_t *bytes, size_t *length) {
    static const uint8_t mark[4] = {'H', 'K', 'w', 'r'};
    static const uint8_t bag[16] = {'z', 'e', 't', 'a', 0x6b, 0x65, 0x49, 0x79, 0xa2, 0x61, 0x67, 0, 0, 0, 0, 1};
    *length = 0;
    switch (selector) {
    case 8: case 32: case 100: case 115:    // lock the device (it has no passcode), promote an assertion, prewarm
        *out_count = 0;
        return 0;
    case 40:                                // generation
        if (*out_count) {out[0] = 0; *out_count = 1;}
        return 0;
    case 23:                                // the keybag's UUID
        memcpy(bytes, bag, sizeof bag); *length = sizeof bag;
        return 0;
    case 10:                                // wrap: handle, class; the key -> the class, 8 bytes more than the key
        if (!data || !size || size > ZETA_AKS_ANSWER_MAX - 8 || in_count < 2) return ZETA_AKS_BAD;
        if ((uint8_t)in[1] == ZETA_AKS_PASSCODE_ONLY) return ZETA_AKS_DENIED;
        memcpy(bytes, mark, sizeof mark);
        bytes[4] = (uint8_t)in[1]; bytes[5] = bytes[6] = bytes[7] = 0;
        memcpy(bytes + 8, data, size);
        zeta_aks_mix(bytes + 8, size);
        if (*out_count) {out[0] = in[1]; *out_count = 1;}
        *length = size + 8;
        return 0;
    case 11:                                // unwrap: handle, class; the wrapped key -> the key
        if (!data || size <= 8 || size > ZETA_AKS_ANSWER_MAX || memcmp(data, mark, sizeof mark)) return ZETA_AKS_BAD;
        if (in_count >= 2 && data[4] != (uint8_t)in[1]) return ZETA_AKS_DENIED;
        memcpy(bytes, data + 8, size - 8);
        zeta_aks_mix(bytes, size - 8);
        *length = size - 8;
        return 0;
    default:
        return ZETA_AKS_NOT_MINE;
    }
}
