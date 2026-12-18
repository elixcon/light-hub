/* Extra TF-PSA-Crypto / mbedTLS trims for the updater.
 *
 * Included at the bottom of ESP-IDF's mbedtls/esp_config.h via
 * MBEDTLS_USER_CONFIG_FILE. Undefines PSA mechanisms that psa/crypto_config.h
 * turns on by default and esp_config.h does not undefine when the matching
 * Kconfig options are off (including PSA_WANT_ALG_RSA_PSS when RSA_C=n).
 *
 * Everything WPA2-PSK, WPA3-SAE (P-256 + SHA-256), and auth.c (PSA SHA-256)
 * need stays enabled: SHA-1, SHA-256, MD5, HMAC, AES ECB/CBC/CMAC, P-256 ECC.
 */
#pragma once

/* RSA-PSS is left defined by psa/crypto_config.h even when CONFIG_MBEDTLS_RSA_C=n. */
#undef PSA_WANT_ALG_RSA_PSS

/* Finite-field DH (not used by WPA2/WPA3-SAE or auth). */
#undef PSA_WANT_ALG_FFDH
#undef PSA_WANT_DH_RFC7919_2048
#undef PSA_WANT_DH_RFC7919_3072
#undef PSA_WANT_DH_RFC7919_4096
#undef PSA_WANT_DH_RFC7919_6144
#undef PSA_WANT_DH_RFC7919_8192
#undef PSA_WANT_KEY_TYPE_DH_PUBLIC_KEY
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_BASIC
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_IMPORT
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_EXPORT
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_GENERATE

/* Key-derivation / TLS / XOF / stream / 802.15.4 modes unused in the updater. */
#undef PSA_WANT_ALG_HKDF
#undef PSA_WANT_ALG_HKDF_EXTRACT
#undef PSA_WANT_ALG_HKDF_EXPAND
#undef PSA_WANT_ALG_PBKDF2_HMAC
#undef PSA_WANT_ALG_PBKDF2_AES_CMAC_PRF_128
#undef PSA_WANT_ALG_TLS12_PRF
#undef PSA_WANT_ALG_TLS12_PSK_TO_MS
#undef PSA_WANT_ALG_SHAKE128
#undef PSA_WANT_ALG_SHAKE256
#undef PSA_WANT_ALG_STREAM_CIPHER
#undef PSA_WANT_ALG_CCM_STAR_NO_TAG
#undef PSA_WANT_ALG_CBC_PKCS7
#undef PSA_WANT_ECC_MONTGOMERY_448

/* Neither WPA nor auth uses SHA-224 or persistent PSA key storage (ITS). */
#undef PSA_WANT_ALG_SHA_224
#undef MBEDTLS_PSA_ACCEL_ALG_SHA_224
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C

/* ESP32-C6's hardware AES driver already implements ECB_NO_PADDING (for
 * 128/256-bit keys, all WPA2/WPA3-SAE uses) and transparent HMAC already
 * handles MD5/SHA-1/SHA-256 (builtin HMAC was only kept for SHA-384/SHA-512,
 * which are off). Drop the duplicate software cipher and HMAC fallbacks. */
#define MBEDTLS_PSA_ACCEL_ALG_ECB_NO_PADDING
#undef MBEDTLS_PSA_BUILTIN_ALG_ECB_NO_PADDING
#undef MBEDTLS_PSA_BUILTIN_ALG_HMAC
