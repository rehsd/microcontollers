#ifndef SHRED_MBEDTLS_CONFIG_H
#define SHRED_MBEDTLS_CONFIG_H

// Mbed TLS for shred OS: what the HTTPS web server, SSH and the web client
// (webget.c, for the browser) need.
//
// - TLS 1.2 server and client. Every current browser speaks it; 1.3 would need Mbed TLS's
//   PSA layer as well, which is a lot more code for no gain in security here.
// - Key exchange ECDHE (X25519 or P-256), signed with the board's P-256 key.
// - Encryption ChaCha20-Poly1305 (fast in software: the RP2350 has no AES
//   hardware) or AES-128/256-GCM.
// - A session cache, so a browser coming back skips the slow key exchange.
// - Certificates and certificate requests can be written (self-signed
//   certificates, 'cert csr') and read (PEM files from \config).
// - SHA-256 in software: the hardware unit is the password hashing's (core 0),
//   and all of this runs on core 1.
// - As a client: servers' RSA and ECDSA certificates, checked against the
//   root certificates in \config\CACERTS.PEM; ECDHE key exchange signed with
//   RSA or ECDSA; AES-GCM, ChaCha20-Poly1305, and AES-CBC for older servers.
//
// On the board the memory comes from a fixed block in PSRAM (tls.c), and the
// random numbers from the RP2350's TRNG (pico_mbedtls.c). The host test build
// (SHRED_HOST) uses malloc and the system's random numbers.

// ---- System ----
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#ifndef SHRED_HOST
#define MBEDTLS_MEMORY_BUFFER_ALLOC_C
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#endif
#define MBEDTLS_DEPRECATED_REMOVED
#define MBEDTLS_ERROR_C                 // readable error messages

// ---- Ciphers and hashes ----
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES          // AES tables in flash, not 8 KB of RAM
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_CIPHER_MODE_CBC         // (the client, for older servers)
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C                  // (the client: old roots signed with it can be read; chains signed with it still aren't trusted)
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C                // certificates signed with SHA-384 (a P-384 CA)
#define MBEDTLS_SHA512_C
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C

// ---- Public keys ----
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_RSA_C                   // (the client: most sites' certificates are RSA)
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PK_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PEM_WRITE_C

// ---- Certificates ----
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_CREATE_C
#define MBEDTLS_X509_CRT_WRITE_C
#define MBEDTLS_X509_CSR_WRITE_C

// ---- TLS ----
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_CACHE_C
#define MBEDTLS_SSL_IN_CONTENT_LEN      16384   // what a browser (or a web server) may send in one record
#define MBEDTLS_SSL_OUT_CONTENT_LEN     4096    // what we send: our choice
#define MBEDTLS_SSL_CACHE_DEFAULT_MAX_ENTRIES 8

#endif // SHRED_MBEDTLS_CONFIG_H
