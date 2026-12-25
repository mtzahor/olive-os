#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <olive/types.h>
#include "wifi_crypto.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int did_selftest = 0;
    if (!did_selftest) {
        if (!wifi_crypto_selftest()) abort();
        did_selftest = 1;
    }
    if (size < 16) return 0;

    u8 digest[20];
    wifi_sha1(data, size, digest);
    wifi_hmac_sha1(data, 16, data + 16, size - 16, digest);

    u8 out_buf[512];
    usize out_len = sizeof(out_buf);
    size_t wrap_in = size - 16;
    if (wrap_in > 256) wrap_in = 256;
    (void)wifi_aes_key_unwrap(data, data + 16, wrap_in, out_buf, &out_len);

    if (size >= 40) {
        u8 hdr[24];
        memcpy(hdr, data + 16, 24);
        const u8 *pt = data + 40;
        size_t pt_len = size - 40;
        if (pt_len > 256) pt_len = 256;

        /* Test decrypt on arbitrary fuzz bytes */
        usize dec_len = sizeof(out_buf);
        u64 pn_out = 0;
        u8 kid_out = 0;
        (void)wifi_ccmp_decrypt(data, data + 16, size - 16 > 300 ? 300 : size - 16,
                                24, out_buf, &dec_len, &pn_out, &kid_out);

        /* Test encrypt/decrypt round-trip + tamper rejection */
        u8 frame[512];
        usize frame_len = sizeof(frame);
        if (wifi_ccmp_encrypt(data, 1, 0, hdr, 24, pt, pt_len, frame, &frame_len)) {
            u8 check[512];
            usize check_len = sizeof(check);
            if (!wifi_ccmp_decrypt(data, frame, frame_len, 24, check, &check_len, &pn_out, &kid_out)) {
                abort();
            }
            if (check_len != pt_len || (pt_len > 0 && memcmp(check, pt, pt_len) != 0)) {
                abort();
            }
            frame[frame_len - 1] ^= 0x01;
            check_len = sizeof(check);
            if (wifi_ccmp_decrypt(data, frame, frame_len, 24, check, &check_len, &pn_out, &kid_out)) {
                abort();
            }
        }
    }
    return 0;
}
