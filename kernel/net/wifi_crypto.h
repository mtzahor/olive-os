#pragma once

#include <olive/types.h>

void wifi_sha1(const u8 *data, usize len, u8 out[20]);
void wifi_hmac_sha1(const u8 *key, usize key_len, const u8 *data, usize data_len, u8 out[20]);

void wifi_pbkdf2_sha1(const u8 *pass, usize pass_len,
                      const u8 *ssid, usize ssid_len,
                      u32 iterations, u8 *out, usize out_len);

void wifi_prf384(const u8 key[32], const char *label,
                 const u8 *data, usize data_len, u8 out[48]);

void wifi_derive_ptk(const u8 pmk[32],
                     const u8 aa[6], const u8 spa[6],
                     const u8 anonce[32], const u8 snonce[32],
                     u8 ptk_out[48]);

void wifi_aes128_encrypt_block(const u8 key[16], const u8 in[16], u8 out[16]);
void wifi_aes128_decrypt_block(const u8 key[16], const u8 in[16], u8 out[16]);

bool wifi_aes_key_unwrap(const u8 kek[16], const u8 *in, usize in_len,
                         u8 *out, usize *out_len);

bool wifi_ccmp_encrypt(const u8 key[16], u64 pn, u8 key_id,
                       const u8 *hdr, usize hdr_len,
                       const u8 *pt, usize pt_len,
                       u8 *out_frame, usize *out_len);

bool wifi_ccmp_decrypt(const u8 key[16],
                       const u8 *frame, usize frame_len, usize hdr_len,
                       u8 *pt_out, usize *pt_len_out,
                       u64 *pn_out, u8 *key_id_out);

bool wifi_crypto_selftest(void);
