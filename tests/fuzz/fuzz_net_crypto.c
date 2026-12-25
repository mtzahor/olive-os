#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "netd.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int did_selftest = 0;
    if (!did_selftest) {
        if (!crypto_selftest()) abort();
        did_selftest = 1;
    }
    if (size < 48) return 0;

    u8 hash[32], prk[32], okm[48];
    sha256_oneshot(data, size, hash);
    hmac_sha256(data, 32, data + 32, size - 32, hash);
    hkdf_extract(data, data + 32, size - 32, prk);
    hkdf_expand_label(prk, "key", hash, 32, okm, 32);

    u8 shared[32];
    x25519_scalarmult(shared, data, data + 16);

    const u8 *aad = data;
    usize aad_len = (usize)(data[0] & 0x1F);
    if (aad_len > 32) aad_len = 32;
    const u8 *nonce = data + 32;
    const u8 *pt = data + 44;
    usize pt_len = size - 44;
    if (pt_len > 512) pt_len = 512;

    u8 ct[512], tag[16], dec[512];
    if (aes128_gcm_encrypt(data, nonce, aad, aad_len, pt, pt_len, ct, tag)) {
        if (!aes128_gcm_decrypt(data, nonce, aad, aad_len, ct, pt_len, tag, dec)) abort();
        if (pt_len > 0 && memcmp(pt, dec, pt_len) != 0) abort();
        tag[0] ^= 0x80;
        if (aes128_gcm_decrypt(data, nonce, aad, aad_len, ct, pt_len, tag, dec)) abort();
    }
    if (chacha20_poly1305_encrypt(data, nonce, aad, aad_len, pt, pt_len, ct, tag)) {
        if (!chacha20_poly1305_decrypt(data, nonce, aad, aad_len, ct, pt_len, tag, dec)) abort();
        if (pt_len > 0 && memcmp(pt, dec, pt_len) != 0) abort();
        tag[15] ^= 0x01;
        if (chacha20_poly1305_decrypt(data, nonce, aad, aad_len, ct, pt_len, tag, dec)) abort();
    }
    return 0;
}
